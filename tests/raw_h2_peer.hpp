#ifndef TINYRPC_TESTS_RAW_H2_PEER_HPP
#define TINYRPC_TESTS_RAW_H2_PEER_HPP

// A peer that speaks just enough HTTP/2 to be the endpoint's client without being one of ours.
//
// The shipped client is a client: it opens a call, waits for the answer and reports it, which is
// the right shape for a test about what a caller sees and the wrong one for a test about what the
// endpoint does on its own clock. Several of those tests need a peer that is deliberately quiet, or
// that never answers a PING, or that sends a request without waiting on the reply -- behaviours a
// correct client will not perform. So this one is hand rolled, and every frame it receives is kept
// so a case can assert on the wire rather than on a summary.

#include "test_socket_compat.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/internal/frame.hpp"
#include "tinyrpc/http2/internal/headers.hpp"
#include "tinyrpc/http2/internal/hpack.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::test {

namespace raw_h2 = ::tinyrpc::http2::internal;

// Waits for a condition the reactor thread publishes. Every assertion about an endpoint's own
// timing needs this: a fixed sleep is either flaky or slow, and a poll on the condition is neither.
template <typename Predicate>
bool eventually(Predicate predicate, int timeout_ms = 3000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return predicate();
}

class RawH2Peer {
public:
    // One frame as it arrived, with the header list decoded when it was a HEADERS frame -- the
    // endpoint's encoder never indexes, so a decoder that starts empty stays in step with it.
    struct Frame {
        raw_h2::FrameType type = raw_h2::FrameType::Data;
        std::uint8_t flags = 0;
        std::uint32_t stream_id = 0;
        std::string payload;
        std::vector<tinyrpc::http2::HeaderField> headers;
    };

    explicit RawH2Peer(NativeSocket fd) : fd_(fd) {}

    // The handshake a client owes a new connection before it may read a frame of its own.
    bool handshake() {
        return send(raw_h2::CLIENT_PREFACE) && send(raw_h2::make_settings_frame({}, 0));
    }

    bool send(std::string_view bytes) {
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const ssize_t sent = tinyrpc::test::send_bytes(
                fd_, bytes.data() + offset, bytes.size() - offset, tinyrpc::SEND_NO_SIGNAL_FLAGS);
            if (sent <= 0) {
                return false;
            }
            offset += static_cast<std::size_t>(sent);
        }
        return true;
    }

    // A unary call: HEADERS naming the path, then the length prefixed message with END_STREAM.
    // `extra` is appended to the request headers as it is, so a case can send `grpc-timeout` or a
    // header the endpoint is expected to refuse.
    bool call(std::string_view path, std::string_view message,
              std::vector<std::pair<std::string, std::string>> extra = {},
              std::uint32_t stream_id = 1) {
        std::vector<std::pair<std::string, std::string>> headers{
            {":method", "POST"},
            {":scheme", "http"},
            {":path", std::string(path)},
            {":authority", "127.0.0.1"},
            {"content-type", std::string(::tinyrpc::http2::GRPC_CONTENT_TYPE)},
            {"te", "trailers"},
        };
        for (auto& field : extra) {
            headers.push_back(std::move(field));
        }
        const std::string block = encoder_.encode(headers);
        std::string out;
        raw_h2::append_frame(out, raw_h2::FrameType::Headers, raw_h2::FLAG_END_HEADERS, stream_id,
                             block);
        const std::string body =
            ::tinyrpc::http2::encode_grpc_message(BufferView(std::string_view(message)));
        raw_h2::append_frame(out, raw_h2::FrameType::Data, raw_h2::FLAG_END_STREAM, stream_id,
                             body);
        return send(out);
    }

    // HEADERS for a call that keeps its half of the stream open. A streaming caller sends its
    // messages one frame at a time, so its request headers cannot carry END_STREAM; this is that
    // call minus the body, which `data()` supplies frame by frame.
    // HEADERS only: the body follows in `data()`. `end_stream` closes the peer's half on the
    // HEADERS, which is what a client-streaming call that carries no message sends.
    bool open_call(std::string_view path,
                   std::vector<std::pair<std::string, std::string>> extra = {},
                   std::uint32_t stream_id = 1, bool end_stream = false) {
        std::vector<std::pair<std::string, std::string>> headers{
            {":method", "POST"},
            {":scheme", "http"},
            {":path", std::string(path)},
            {":authority", "127.0.0.1"},
            {"content-type", std::string(::tinyrpc::http2::GRPC_CONTENT_TYPE)},
            {"te", "trailers"},
        };
        for (auto& field : extra) {
            headers.push_back(std::move(field));
        }
        const std::string block = encoder_.encode(headers);
        std::string out;
        raw_h2::append_frame(out, raw_h2::FrameType::Headers,
                             end_stream ? raw_h2::FLAG_END_HEADERS | raw_h2::FLAG_END_STREAM
                                        : raw_h2::FLAG_END_HEADERS,
                             stream_id, block);
        return send(out);
    }

    // Hands window back to the endpoint: what a reader that is keeping up does, and what a case
    // has to do by hand when it wants an answer that queues behind the window to finish.
    bool window_update(std::uint32_t stream_id, std::uint32_t increment) {
        return send(raw_h2::make_window_update(stream_id, increment));
    }

    // What a client that gave up sends: the call is over for the peer whether or not it was
    // answered, and the endpoint has to tell its handler that rather than wait for a message that
    // will never come.
    bool reset(std::uint32_t stream_id, tinyrpc::http2::internal::FrameError error) {
        return send(raw_h2::make_rst_stream(stream_id, error));
    }

    // One DATA frame, with END_STREAM only when the case says the peer is done. Splitting a
    // message across frames and ending the peer's half on a frame boundary of its own choosing
    // are both behaviours a foreign client has and this peer has to be able to reproduce.
    bool data(std::uint32_t stream_id, std::string_view bytes, bool end_stream) {
        std::string out;
        raw_h2::append_frame(out, raw_h2::FrameType::Data, end_stream ? raw_h2::FLAG_END_STREAM : 0,
                             stream_id, bytes);
        return send(out);
    }

    // Consumes whatever the endpoint sends for `timeout_ms`, acknowledging each PING when
    // `answer` is set. Returns how many probes were answered; `closed` reports EOF.
    std::size_t pump(int timeout_ms, bool answer, bool* closed = nullptr) {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        std::size_t answered = 0;
        for (;;) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  deadline - std::chrono::steady_clock::now())
                                  .count();
            if (left <= 0) {
                break;
            }
            pollfd pending{};
            pending.fd = fd_;
            pending.events = POLLIN;
            if (tinyrpc::test::poll(&pending, 1, static_cast<int>(left)) <= 0) {
                break;
            }
            char chunk[1024];
            const ssize_t received = tinyrpc::test::recv_bytes(fd_, chunk, sizeof(chunk), 0);
            if (received == 0) {
                if (closed != nullptr) {
                    *closed = true;
                }
                break;
            }
            if (received < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                    continue;
                }
                if (closed != nullptr) {
                    *closed = true;
                }
                break;
            }
            incoming_.append(chunk, static_cast<std::size_t>(received));
            answered += consume(answer);
        }
        return answered;
    }

    // Pumps until the condition holds, and fails the case by returning false when it does not.
    // Written as a loop over pump() so the reply and the timing are observed the same way a case
    // would observe them by hand.
    template <typename Predicate>
    bool pump_until(Predicate predicate, int timeout_ms = 3000) {
        return eventually(
            [this, &predicate] {
                (void)pump(3, true);
                return predicate();
            },
            timeout_ms);
    }

    const std::vector<Frame>& frames() const noexcept { return frames_; }

    // The `grpc-status` of the trailers that closed a stream, or -1 when none has arrived. The
    // status is a header value as the endpoint wrote it, so a case can compare it to the code it
    // expects without re-implementing the mapping.
    int grpc_status(std::uint32_t stream_id) const {
        for (const Frame& frame : frames_) {
            if (frame.type != raw_h2::FrameType::Headers || frame.stream_id != stream_id) {
                continue;
            }
            for (const auto& field : frame.headers) {
                if (field.name == "grpc-status") {
                    return std::stoi(field.value);
                }
            }
        }
        return -1;
    }

    // Whether a stream was answered with END_STREAM, which is what "the call is over" looks like
    // on the wire from the peer's side.
    // The `grpc-message` of the trailers that closed a stream, empty when none arrived: the only
    // place the reason for a status travels, and the one a refused call is told apart by.
    std::string grpc_message(std::uint32_t stream_id) const {
        for (const Frame& frame : frames_) {
            if (frame.type != raw_h2::FrameType::Headers || frame.stream_id != stream_id) {
                continue;
            }
            for (const auto& field : frame.headers) {
                if (field.name == "grpc-message") {
                    return field.value;
                }
            }
        }
        return {};
    }

    bool stream_closed(std::uint32_t stream_id) const {
        for (const Frame& frame : frames_) {
            if (frame.stream_id != stream_id) {
                continue;
            }
            if (raw_h2::has_flag(frame_header(frame), raw_h2::FLAG_END_STREAM)) {
                return true;
            }
        }
        return false;
    }

private:
    static raw_h2::FrameHeader frame_header(const Frame& frame) {
        raw_h2::FrameHeader header;
        header.type = frame.type;
        header.flags = frame.flags;
        header.stream_id = frame.stream_id;
        header.length = static_cast<std::uint32_t>(frame.payload.size());
        return header;
    }

    std::size_t consume(bool answer) {
        std::size_t answered = 0;
        std::size_t offset = 0;
        while (incoming_.size() - offset >= raw_h2::FRAME_HEADER_SIZE) {
            const auto header = raw_h2::parse_frame_header(
                BufferView(incoming_.data() + offset, incoming_.size() - offset));
            if (!header.has_value()) {
                break;
            }
            const std::size_t total = raw_h2::FRAME_HEADER_SIZE + header.value().length;
            if (incoming_.size() - offset < total) {
                break;
            }
            const char* body = incoming_.data() + offset + raw_h2::FRAME_HEADER_SIZE;
            if (header.value().type == raw_h2::FrameType::Ping && header.value().length == 8) {
                if (!raw_h2::has_flag(header.value(), raw_h2::FLAG_ACK)) {
                    std::array<std::uint8_t, 8> payload{};
                    std::memcpy(payload.data(), body, payload.size());
                    if (answer) {
                        (void)send(raw_h2::make_ping(true, payload));
                    }
                    ++answered;
                }
            } else if (header.value().type == raw_h2::FrameType::Headers) {
                Frame frame;
                frame.type = header.value().type;
                frame.flags = header.value().flags;
                frame.stream_id = header.value().stream_id;
                frame.payload.assign(body, header.value().length);
                const auto decoded = decoder_.decode(BufferView(frame.payload));
                if (decoded.has_value()) {
                    frame.headers = decoded.value();
                }
                frames_.push_back(std::move(frame));
            } else {
                Frame frame;
                frame.type = header.value().type;
                frame.flags = header.value().flags;
                frame.stream_id = header.value().stream_id;
                frame.payload.assign(body, header.value().length);
                frames_.push_back(std::move(frame));
            }
            offset += total;
        }
        incoming_.erase(0, offset);
        return answered;
    }

    NativeSocket fd_;
    std::string incoming_;
    // Stateful on purpose: a decoder that started over per block would lose the dynamic table the
    // moment the endpoint's encoder decided to index a field.
    ::tinyrpc::http2::internal::HpackDecoder decoder_;
    ::tinyrpc::http2::internal::HpackEncoder encoder_;
    std::vector<Frame> frames_;
};

}  // namespace tinyrpc::test

#endif  // TINYRPC_TESTS_RAW_H2_PEER_HPP
