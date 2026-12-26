#ifndef TINYRPC_HTTP2_CLIENT_HPP
#define TINYRPC_HTTP2_CLIENT_HPP

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/internal/frame.hpp"
#include "tinyrpc/http2/internal/grpc_compression.hpp"
#include "tinyrpc/http2/internal/grpc_timeout.hpp"
#include "tinyrpc/http2/internal/headers.hpp"
#include "tinyrpc/http2/internal/hpack.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/internal/transport_status.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/tls/alpn.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/net/tls/resolve.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/net/tls/tls_transport.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/util/base64.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc::http2 {

// A gRPC client: one connection, one call at a time, blocking with a deadline.
//
// The shape is the one a caller who wants to reach a gRPC service from C++ needs, not a
// general purpose HTTP/2 stack. What it does implement is everything a real server will
// exercise: the preface and SETTINGS exchange with its acknowledgement, HPACK on both sides
// with a dynamic table that survives across calls, flow control in both directions (a request
// larger than the peer's 64 KiB window is sent as the window opens, and a response is acked as
// it is consumed), the trailers that carry `grpc-status`, a response header block split across
// CONTINUATION frames, DATA padding, and the percent encoding of `grpc-message`.
//
// What it deliberately leaves out: multiplexing several calls on one connection (the calls are
// sequential, which is what makes the flow control above tractable), server push (a client
// that advertised ENABLE_PUSH=0 cannot be sent any), and streaming RPCs. A second connection is
// what concurrency costs, and a caller who needs it keeps a pool of these.

// One reply-compression algorithm this client accepts: the name a peer sees in
// `grpc-accept-encoding`, and the decompressor behind it. A name here is a promise this client
// can decode it; a reply compressed with anything else is refused rather than read as text.
struct AcceptedEncoding {
    std::string name;
    std::shared_ptr<const codec::Compressor> compressor;
};

struct ClientOptions {
    std::uint32_t connect_timeout_ms = CLIENT_DEFAULT_CONNECT_TIMEOUT_MS;
    // One budget for the whole call, not per read: a peer that drips a byte at a time must not
    // be able to hold a caller longer than it asked for.
    std::uint32_t request_timeout_ms = CLIENT_DEFAULT_REQUEST_TIMEOUT_MS;
    // Largest message accepted in either direction. The stream may buffer more than this (it
    // carries a five byte prefix and the peer's framing), which is why the two numbers are
    // separate here as well as on the server.
    std::size_t max_message_size = GRPC_MESSAGE_LIMIT;
    // Where an ALPN rejection is counted. Optional: a caller without a registry pays one null
    // check and still gets the log line, which is the part that names the protocol.
    metrics::Registry* metrics = nullptr;

    // Reply compression this client accepts, each entry naming the encoding and carrying the
    // decompressor behind it. The names are what `grpc-accept-encoding` advertises, and a reply
    // that arrives in anything else is refused rather than handed back as text: the peer was
    // told exactly what this client can decode, so a different name is a peer at fault.
    //
    // Injected rather than looked up here because this header is the wire, not the policy: the
    // build's compressor registry lives in the library, and a caller that wants compression says
    // which ones it means.
    std::vector<AcceptedEncoding> accept_encodings;

    // Request compression. Null sends requests as they are and advertises no `grpc-encoding`;
    // setting a compressor without naming its encoding is refused at call time, because the peer
    // would otherwise have to guess how to read the payload.
    std::shared_ptr<const codec::Compressor> request_compressor;
    std::string request_encoding;
};

// One answered call.
struct CallResult {
    GrpcStatus status = GrpcStatus::Ok;
    std::string status_message;
    std::string message;
    // The rich status, when the peer sent `grpc-status-details-bin`: base64 decoded and parsed
    // back into the code, the message and the opaque details. Absent -- the usual case -- means
    // the peer described its answer with the two plain trailers alone.
    std::optional<GrpcStatusDetails> status_details;
    // The trailing header block, so a caller can read a custom trailer without this layer
    // deciding which trailers matter.
    std::vector<std::pair<std::string, std::string>> trailers;
};

class Client {
public:
    using Clock = std::chrono::steady_clock;

    explicit Client(ClientOptions options = {}) : options_(std::move(options)) {}

    ~Client() { close(); }

    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    // Serves the connection over TLS. The context's options should list `h2` in `alpn`, and a
    // server behind a mux only speaks HTTP/2 to a client that named it.
    void use_tls(std::shared_ptr<tls::Context> context) { tls_context_ = std::move(context); }

    // Serves the connection over the [tls] section this client carries. Asked per connection, so a
    // reload reaches the next dial; setting it next to `use_tls` is refused at connect().
    void set_tls(tinyrpc::tls::Assembly assembly) {
        close();
        tls_ = std::move(assembly);
    }

    // Dials and completes the preface exchange: our SETTINGS out, the peer's SETTINGS in and
    // acknowledged. A connection that gets this far can be called on.
    Expected<void> connect(std::string_view ip, std::uint16_t port) {
        close();
        const auto address = make_socket_address(ip, port);
        if (!address.has_value()) {
            return ErrorCode::ADDRESS_INVALID;
        }
        auto socket = create_tcp_socket(address->family());
        if (!socket.has_value()) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        FdGuard guard = std::move(*socket);
        const NativeSocket fd = guard.get();
        const DialResult dial = dial_socket(fd, *address, options_.connect_timeout_ms);
        if (dial.status == DialResult::Status::TIMED_OUT) {
            return ErrorCode::CONNECTION_TIMEOUT;
        }
        if (dial.status == DialResult::Status::FAILED) {
            // This client answers a dial it could not complete the same way, refused or not: a
            // caller holding an h2 connection has nothing to do with the difference.
            return ErrorCode::HTTP_CONNECTION_REFUSED;
        }
        (void)set_socket_option(fd, IPPROTO_TCP, TCP_NODELAY, 1);

        // Where the record layer comes from: the [tls] section this client carries, or a context
        // handed over directly. Resolved before the preface is written, so a wiring mistake is an
        // error the caller reads instead of a frame the peer rejects.
        const auto wired = resolve_tls(tls_, custom_layer(), tls::Endpoint::connect(ip));
        if (!wired) {
            return wired.error();
        }
        if (wired.value() != nullptr) {
            transport_ = (*wired.value())(std::move(guard));
        } else {
            transport_ = std::make_unique<PlainTransport>(std::move(guard));
        }
        if (transport_ == nullptr || !is_valid_native_socket(transport_->fd())) {
            transport_.reset();
            return ErrorCode::SOCKET_IO_ERROR;
        }
        authority_ = bracketed_host(ip);
        authority_ += ':';
        authority_ += std::to_string(port);

        const Clock::time_point deadline =
            Clock::now() + std::chrono::milliseconds(options_.request_timeout_ms);
        const Expected<void> plaintext = await_plaintext(deadline);
        if (!plaintext) {
            close();
            return plaintext.error();
        }
        // The handshake is the only point where both facts hold at once: the peer agreed on a
        // protocol, and not one application byte has left. A protocol this client does not
        // speak is answered here, instead of by the peer's frame parser -- and over TLS, so is
        // *no* protocol: RFC 9113 section 3.2 makes ALPN part of speaking h2 over `https`, so a
        // handshake that settled on nothing is a server that declined, not an h2c endpoint.
        // (A plaintext dial negotiates nothing by definition and must keep working.)
        protocol_ = std::string(transport_->negotiated_protocol());
        if (!::tinyrpc::tls::alpn_permits_h2(protocol_) || (protocol_.empty() && tls_active())) {
            ::tinyrpc::tls::note_alpn_rejection(options_.metrics, ::tinyrpc::tls::AlpnRole::Client,
                                                protocol_);
            close();
            return ErrorCode::TLS_ALPN_MISMATCH;
        }
        std::string greeting(::tinyrpc::http2::internal::CLIENT_PREFACE);
        greeting += ::tinyrpc::http2::internal::make_settings_frame(client_settings(), 0);
        const Expected<void> sent = send_all(BufferView(greeting), deadline);
        if (!sent) {
            close();
            return sent.error();
        }
        // The peer's SETTINGS, and nothing else, is what makes the connection callable: until it
        // arrives the frame sizes and window this client would use are guesses.
        peer_ready_ = false;
        const Expected<void> settled = read_until([this]() { return peer_ready_; }, deadline);
        if (!settled) {
            close();
            return settled.error();
        }
        return make_ok();
    }

    // One unary call. `path` is the gRPC method path, `/package.Service/Method`, and `message`
    // is the payload without the five byte prefix. `timeout_ms` is the budget for this call; zero
    // means the one the connection was configured with, and either way it is what `grpc-timeout`
    // tells the peer -- a deadline the far end can stop working towards.
    //
    // `extra_headers` is the caller's own metadata, which the native protocol carries inside the
    // frame and this one has to spell out: names must already be lowercase, because HTTP/2 says
    // so and this function does not fold them for you. Two kinds are dropped here rather than
    // sent -- a pseudo header, which is the transport's to decide, and a name this function
    // wrote itself, because a second `grpc-timeout` is a request no endpoint can read and the
    // one that counts is the deadline this call was given.
    Expected<CallResult> unary(std::string_view path, BufferView message,
                               std::uint32_t timeout_ms = 0,
                               const std::vector<HeaderField>& extra_headers = {}) {
        if (transport_ == nullptr || !peer_ready_) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        if (message.size() > options_.max_message_size) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        const std::uint32_t budget_ms = timeout_ms == 0 ? options_.request_timeout_ms : timeout_ms;
        const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(budget_ms);
        const std::uint32_t stream_id = next_stream_id_;
        next_stream_id_ += 2;

        reply_ = CallResult{};
        reply_body_.clear();
        reply_encoding_.clear();
        reply_finished_ = false;
        reply_headers_seen_ = false;
        header_block_open_ = false;
        header_block_.clear();
        stream_send_window_ = peer_.initial_window_size;
        send_error_ = ErrorCode::OK;

        std::string wire;
        std::vector<std::pair<std::string, std::string>> headers{
            {":method", "POST"},
            {":scheme", tls_active() ? "https" : "http"},
            {":path", std::string(path)},
            {":authority", authority_},
            {"content-type", std::string(GRPC_CONTENT_TYPE)},
            {"te", "trailers"},
            {"grpc-timeout", ::tinyrpc::http2::internal::format_grpc_timeout(budget_ms)},
        };
        if (!options_.accept_encodings.empty()) {
            std::string advertising;
            for (const AcceptedEncoding& encoding : options_.accept_encodings) {
                if (!advertising.empty()) {
                    advertising.push_back(',');
                }
                advertising.append(encoding.name);
            }
            headers.emplace_back("grpc-accept-encoding", std::move(advertising));
        }
        if (options_.request_compressor != nullptr && !options_.request_encoding.empty()) {
            headers.emplace_back("grpc-encoding", options_.request_encoding);
        }
        for (const HeaderField& field : extra_headers) {
            if (field.name.empty() || field.name.front() == ':') {
                continue;
            }
            bool taken = false;
            for (const auto& written : headers) {
                if (written.first == field.name) {
                    taken = true;
                    break;
                }
            }
            if (taken) {
                continue;
            }
            headers.emplace_back(field.name, field.value);
        }
        ::tinyrpc::http2::internal::append_frame(
            wire, ::tinyrpc::http2::internal::FrameType::Headers,
            ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream_id, encoder_.encode(headers));
        const Expected<void> head = send_all(BufferView(wire), deadline);
        if (!head) {
            close();
            return head.error();
        }
        // Compressed before it is framed, so the five byte prefix carries the flag the peer reads
        // before it decides how to decode. A payload the compressor refuses is a local failure and
        // never reaches the wire.
        //
        // An empty message is sent as it is, not compressed: gRPC allows a request whose message is
        // zero bytes, every compressor in this tree refuses an empty input, and a block carrying
        // nothing but the coding's own header can only grow it. The prefix flag, not the header,
        // is what a peer reads per message, so an uncompressed empty message under a
        // `grpc-encoding` this client did advertise is exactly the case that flag exists for.
        Buffer squeezed;
        BufferView payload = message;
        bool compressed = false;
        if (options_.request_compressor != nullptr && !options_.request_encoding.empty() &&
            !message.empty()) {
            const Expected<void> squeezed_ok =
                options_.request_compressor->compress(message, squeezed);
            if (!squeezed_ok) {
                return squeezed_ok.error();
            }
            payload = squeezed.view();
            compressed = true;
        }
        const Expected<void> body = send_body(stream_id, payload, deadline, compressed);
        if (!body) {
            close();
            return body.error();
        }
        const Expected<void> received = read_until([this]() { return reply_finished_; }, deadline);
        if (!received) {
            close();
            return received.error();
        }
        if (send_error_ != ErrorCode::OK) {
            return send_error_;
        }
        if (reply_.status != GrpcStatus::Ok) {
            return reply_;
        }
        if (reply_body_.empty()) {
            // A Trailers-Only reply that says OK: nothing to parse, and nothing missing either.
            return reply_;
        }
        const auto length = peek_grpc_length(BufferView(reply_body_));
        if (!length.has_value()) {
            return length.error();
        }
        if (length.value() > options_.max_message_size) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        if (reply_body_.size() < GRPC_PREFIX_SIZE + length.value()) {
            return ErrorCode::GRPC_INVALID_MESSAGE;
        }
        if (!::tinyrpc::http2::valid_grpc_flag(static_cast<std::uint8_t>(reply_body_[0]))) {
            // 0 and 1 are the only two values the prefix defines. A third one is a malformed
            // message, not a compression marker: reading it as "compressed" would send the bytes
            // looking for a decoder under an encoding the peer never named.
            return ErrorCode::GRPC_INVALID_MESSAGE;
        }
        if (reply_body_[0] == '\x01') {
            // The peer compressed. Only a name this client advertised may arrive here -- anything
            // else would hand back compressed bytes under a plain name, which is worse than
            // failing, because the caller has no way to notice.
            const codec::Compressor* decoder = nullptr;
            for (const AcceptedEncoding& encoding : options_.accept_encodings) {
                if (::tinyrpc::http2::internal::ascii_equal_folded(encoding.name,
                                                                   reply_encoding_)) {
                    decoder = encoding.compressor.get();
                    break;
                }
            }
            if (decoder == nullptr) {
                return ErrorCode::GRPC_INVALID_MESSAGE;
            }
            Buffer plain;
            const Expected<void> decoded = decoder->decompress(
                BufferView(reply_body_).subview(GRPC_PREFIX_SIZE, length.value()),
                options_.max_message_size, plain);
            if (!decoded) {
                return decoded.error();
            }
            reply_.message = plain.to_string();
            return reply_;
        }
        reply_.message = reply_body_.substr(GRPC_PREFIX_SIZE, length.value());
        return reply_;
    }

    void close() noexcept {
        transport_.reset();
        incoming_.clear();
        reply_encoding_.clear();
        peer_ready_ = false;
        protocol_.clear();
        peer_ = ::tinyrpc::http2::internal::PeerSettings{};
        conn_send_window_ =
            static_cast<std::int64_t>(::tinyrpc::http2::internal::DEFAULT_INITIAL_WINDOW_SIZE);
        stream_send_window_ =
            static_cast<std::int64_t>(::tinyrpc::http2::internal::DEFAULT_INITIAL_WINDOW_SIZE);
        next_stream_id_ = 1;
    }

    bool connected() const noexcept { return transport_ != nullptr; }

    // What ALPN settled on, empty on a plaintext connection. `h2` is the only answer a server
    // that also speaks HTTP/1 gives when the call is allowed through.
    std::string_view negotiated_protocol() const noexcept { return protocol_; }

private:
    static std::vector<Setting> client_settings() {
        // ENABLE_PUSH=0 because this client has nowhere to put a promised stream, and
        // INITIAL_WINDOW_SIZE at the protocol default so a server's first DATA frame is never
        // larger than a window this side actually keeps.
        return {
            {::tinyrpc::http2::internal::SETTING_ENABLE_PUSH, 0},
            {::tinyrpc::http2::internal::SETTING_INITIAL_WINDOW_SIZE,
             ::tinyrpc::http2::internal::DEFAULT_INITIAL_WINDOW_SIZE},
            {::tinyrpc::http2::internal::SETTING_MAX_FRAME_SIZE, HTTP2_MAX_FRAME_SIZE},
        };
    }

    static bool wait_ready(NativeSocket fd, bool readable, bool writable,
                           Clock::time_point deadline) {
        for (;;) {
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now())
                    .count();
            if (remaining <= 0) {
                return false;
            }
            const int ready = wait_socket_ready(
                fd, readable, writable, remaining > 1000 ? 1000 : static_cast<int>(remaining));
            if (ready > 0) {
                return true;
            }
            if (ready == 0) {
                continue;  // the budget, not the wait, is what ends this
            }
            if (socket_error_interrupted(::tinyrpc::net::internal::last_socket_error())) {
                continue;
            }
            return false;
        }
    }

    // Drives a transport level handshake to completion. A plain socket is ready immediately, so
    // this costs one branch; a record layer needs several readiness turns, and only the socket
    // can say when. Nothing above this decides what to send before it returns, because what was
    // negotiated is only known once it does.
    Expected<void> await_plaintext(Clock::time_point deadline) {
        while (!transport_->plaintext_ready()) {
            // The empty write is what drives the handshake: it produces the next flight and
            // pushes what the record layer owes. That same call can be the one that finishes
            // it, so its verdict is read here -- waiting on a socket that has nothing left to
            // deliver would turn a finished handshake into a timeout.
            (void)transport_->write(BufferView{});
            if (transport_->plaintext_ready()) {
                break;
            }
            const std::optional<IoStatus> status = transport_->last_status();
            if (status == IoStatus::FAILED) {
                return ErrorCode::IO_ERROR;
            }
            if (status == IoStatus::PEER_CLOSED) {
                return ErrorCode::CONNECTION_CLOSED;
            }
            if (!wait_ready(transport_->fd(), true, true, deadline)) {
                return ErrorCode::CONNECTION_TIMEOUT;
            }
        }
        return make_ok();
    }

    Expected<void> send_all(BufferView bytes, Clock::time_point deadline) {
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const std::ptrdiff_t sent =
                transport_->write(BufferView(bytes.data() + offset, bytes.size() - offset));
            if (sent > 0) {
                offset += static_cast<std::size_t>(sent);
                continue;
            }
            const IoStatus status =
                sent == 0 ? IoStatus::WOULD_BLOCK
                          : ::tinyrpc::net::internal::io_status_after(
                                *transport_, ::tinyrpc::net::internal::last_socket_error());
            if (status == IoStatus::INTERRUPTED) {
                continue;
            }
            if (status == IoStatus::WOULD_BLOCK) {
                if (!wait_ready(transport_->fd(), false, true, deadline)) {
                    return ErrorCode::CONNECTION_TIMEOUT;
                }
                continue;
            }
            return ErrorCode::IO_ERROR;
        }
        return make_ok();
    }

    // Writes one length prefixed message as DATA frames, waiting for the peer's window when the
    // message is larger than what the connection may have in flight.
    Expected<void> send_body(std::uint32_t stream_id, BufferView message,
                             Clock::time_point deadline, bool compressed = false) {
        const std::string prefixed = encode_grpc_message(message, compressed);
        BufferView pending(prefixed);
        bool first = true;
        while (!pending.empty() || first) {
            std::int64_t allowed =
                std::min<std::int64_t>({stream_send_window_, conn_send_window_,
                                        static_cast<std::int64_t>(peer_.max_frame_size)});
            if (allowed <= 0) {
                // Nothing may go out until the peer grants window. Reading is the only way that
                // grant arrives, so the frames that come meanwhile are processed here.
                if (!wait_ready(transport_->fd(), true, false, deadline)) {
                    return ErrorCode::CONNECTION_TIMEOUT;
                }
                const Expected<void> pumped = pump_frames(deadline);
                if (!pumped) {
                    return pumped.error();
                }
                continue;
            }
            const auto length = static_cast<std::size_t>(
                std::min<std::int64_t>(allowed, static_cast<std::int64_t>(pending.size())));
            const bool last = length >= pending.size();
            const BufferView part = pending.subview(0, length);
            std::string frame;
            ::tinyrpc::http2::internal::append_frame(
                frame, ::tinyrpc::http2::internal::FrameType::Data,
                last ? ::tinyrpc::http2::internal::FLAG_END_STREAM : 0, stream_id,
                part.as_string_view());
            const Expected<void> sent = send_all(BufferView(frame), deadline);
            if (!sent) {
                return sent.error();
            }
            stream_send_window_ -= static_cast<std::int64_t>(length);
            conn_send_window_ -= static_cast<std::int64_t>(length);
            pending = pending.drop(length);
            first = false;
        }
        return make_ok();
    }

    // Reads whatever the socket has and handles every complete frame in it.
    Expected<void> pump_frames(Clock::time_point deadline) {
        std::uint8_t chunk[4096];
        for (;;) {
            const std::ptrdiff_t received =
                transport_->read(MutableBufferView(chunk, sizeof(chunk)));
            if (received > 0) {
                incoming_.append(chunk, static_cast<std::size_t>(received));
                continue;
            }
            if (received == 0) {
                return ErrorCode::CONNECTION_CLOSED;
            }
            const IoStatus status = ::tinyrpc::net::internal::io_status_after(
                *transport_, ::tinyrpc::net::internal::last_socket_error());
            if (status == IoStatus::INTERRUPTED) {
                continue;
            }
            if (status == IoStatus::WOULD_BLOCK) {
                break;
            }
            if (status == IoStatus::PEER_CLOSED) {
                return ErrorCode::CONNECTION_CLOSED;
            }
            return ErrorCode::IO_ERROR;
        }
        for (;;) {
            const BufferView pending = incoming_.view();
            if (pending.size() < ::tinyrpc::http2::internal::FRAME_HEADER_SIZE) {
                return make_ok();
            }
            const auto parsed = ::tinyrpc::http2::internal::parse_frame_header(pending);
            if (!parsed.has_value()) {
                return ErrorCode::HTTP2_MALFORMED_FRAME;
            }
            const ::tinyrpc::http2::internal::FrameHeader frame = parsed.value();
            if (frame.length > peer_.max_frame_size) {
                return ErrorCode::HTTP2_MALFORMED_FRAME;
            }
            if (pending.size() < ::tinyrpc::http2::internal::FRAME_HEADER_SIZE + frame.length) {
                return make_ok();
            }
            const BufferView payload =
                pending.subview(::tinyrpc::http2::internal::FRAME_HEADER_SIZE, frame.length);
            const Expected<void> handled = handle_frame(frame, payload, deadline);
            incoming_.consume(::tinyrpc::http2::internal::FRAME_HEADER_SIZE + frame.length);
            if (!handled) {
                return handled.error();
            }
        }
    }

    Expected<void> read_until(const std::function<bool()>& done, Clock::time_point deadline) {
        while (!done()) {
            // The transport is drained before the socket is armed for a wait: a record layer
            // answers from its own buffer first, and a stream it has already seen close says
            // the connection is gone. Waiting first would let a descriptor that cannot report
            // readiness turn that close into a timeout.
            const Expected<void> pumped = pump_frames(deadline);
            if (!pumped) {
                return pumped.error();
            }
            if (done()) {
                break;
            }
            if (!wait_ready(transport_->fd(), true, false, deadline)) {
                return ErrorCode::CONNECTION_TIMEOUT;
            }
        }
        return make_ok();
    }

    Expected<void> handle_frame(const ::tinyrpc::http2::internal::FrameHeader& frame,
                                BufferView payload, Clock::time_point deadline) {
        if (header_block_open_ &&
            frame.type != ::tinyrpc::http2::internal::FrameType::Continuation) {
            // RFC 9113 section 6.2: a header block is CONTINUATION frames and nothing
            // else until END_HEADERS.
            return ErrorCode::HTTP2_PROTOCOL_ERROR;
        }
        switch (frame.type) {
            case ::tinyrpc::http2::internal::FrameType::Settings:
                return handle_settings(frame, payload);
            case ::tinyrpc::http2::internal::FrameType::Ping:
                return handle_ping(frame, payload, deadline);
            case ::tinyrpc::http2::internal::FrameType::Headers:
                return handle_headers_frame(frame, payload);
            case ::tinyrpc::http2::internal::FrameType::Continuation:
                return handle_continuation_frame(frame, payload);
            case ::tinyrpc::http2::internal::FrameType::Data:
                return handle_data(frame, payload);
            case ::tinyrpc::http2::internal::FrameType::WindowUpdate: {
                const auto increment = ::tinyrpc::http2::internal::parse_window_update(payload);
                if (!increment.has_value()) {
                    return ErrorCode::HTTP2_PROTOCOL_ERROR;
                }
                const auto delta = static_cast<std::int64_t>(increment.value());
                // A window may not grow past 2^31-1; a peer that pushes it there ends the
                // call, which is the bound the server keeps on its own windows.
                if (frame.stream_id == 0) {
                    if (!::tinyrpc::http2::internal::add_window(conn_send_window_, delta)) {
                        return ErrorCode::HTTP2_STREAM_ERROR;
                    }
                } else if (frame.stream_id == next_stream_id_ - 2) {
                    if (!::tinyrpc::http2::internal::add_window(stream_send_window_, delta)) {
                        return ErrorCode::HTTP2_STREAM_ERROR;
                    }
                }
                return make_ok();
            }
            case ::tinyrpc::http2::internal::FrameType::RstStream: {
                const auto error = ::tinyrpc::http2::internal::parse_rst_stream(payload);
                if (!error.has_value()) {
                    return ErrorCode::HTTP2_MALFORMED_FRAME;
                }
                reply_finished_ = true;
                reply_.status = GrpcStatus::Unavailable;
                reply_.status_message = "stream reset by the peer";
                if (error.value() == ::tinyrpc::http2::internal::FrameError::Cancel) {
                    reply_.status = GrpcStatus::Cancelled;
                }
                return make_ok();
            }
            case ::tinyrpc::http2::internal::FrameType::GoAway:
                return ErrorCode::CONNECTION_CLOSED;
            case ::tinyrpc::http2::internal::FrameType::PushPromise:
                // A promise to a client that advertised ENABLE_PUSH=0 is a protocol error, and
                // this client has nowhere to receive one anyway.
                return ErrorCode::HTTP2_PROTOCOL_ERROR;
            default:
                // PRIORITY, and anything the peer invented: ignored, as the protocol asks.
                return make_ok();
        }
    }

    Expected<void> handle_settings(const ::tinyrpc::http2::internal::FrameHeader& frame,
                                   BufferView payload) {
        if (frame.stream_id != 0) {
            return ErrorCode::HTTP2_PROTOCOL_ERROR;
        }
        if (::tinyrpc::http2::internal::has_flag(frame, ::tinyrpc::http2::internal::FLAG_ACK)) {
            return payload.empty() ? make_ok() : ErrorCode::HTTP2_MALFORMED_FRAME;
        }
        const Expected<void> applied = ::tinyrpc::http2::internal::apply_settings(payload, peer_);
        if (!applied) {
            return ErrorCode::HTTP2_PROTOCOL_ERROR;
        }
        peer_ready_ = true;
        const std::string ack = ::tinyrpc::http2::internal::make_settings_ack();
        return send_all(BufferView(ack), Clock::now() + std::chrono::milliseconds(1000));
    }

    Expected<void> handle_ping(const ::tinyrpc::http2::internal::FrameHeader& frame,
                               BufferView payload, Clock::time_point deadline) {
        if (payload.size() != 8) {
            return ErrorCode::HTTP2_MALFORMED_FRAME;
        }
        if (::tinyrpc::http2::internal::has_flag(frame, ::tinyrpc::http2::internal::FLAG_ACK)) {
            return make_ok();
        }
        std::array<std::uint8_t, 8> echoed{};
        std::memcpy(echoed.data(), payload.data(), echoed.size());
        const std::string ack = ::tinyrpc::http2::internal::make_ping(true, echoed);
        return send_all(BufferView(ack), deadline);
    }

    // A HEADERS frame that opens a response header block. Splitting the block across
    // CONTINUATION frames is the sender's choice, so the fragments are collected and the
    // block is decoded once END_HEADERS arrives, as the server does for a request.
    Expected<void> handle_headers_frame(const ::tinyrpc::http2::internal::FrameHeader& frame,
                                        BufferView payload) {
        if (header_block_open_ || frame.stream_id != current_stream_id()) {
            return ErrorCode::HTTP2_PROTOCOL_ERROR;
        }
        header_block_open_ = true;
        header_block_.clear();
        header_fragments_ = 0;
        header_block_end_stream_ = ::tinyrpc::http2::internal::has_flag(
            frame, ::tinyrpc::http2::internal::FLAG_END_STREAM);
        return collect_header_fragment(frame, payload);
    }

    // A CONTINUATION frame of the open block, which belongs to the stream of the call.
    Expected<void> handle_continuation_frame(const ::tinyrpc::http2::internal::FrameHeader& frame,
                                             BufferView payload) {
        if (frame.stream_id != current_stream_id()) {
            return ErrorCode::HTTP2_PROTOCOL_ERROR;
        }
        return collect_header_fragment(frame, payload);
    }

    // Appends one fragment to the open block and decodes the whole block on END_HEADERS.
    Expected<void> collect_header_fragment(const ::tinyrpc::http2::internal::FrameHeader& frame,
                                           BufferView payload) {
        const auto fragment = ::tinyrpc::http2::internal::header_fragment(frame, payload);
        if (!fragment.has_value()) {
            return ErrorCode::HTTP2_MALFORMED_FRAME;
        }
        const BufferView bytes = fragment.value().bytes;
        header_block_.append(bytes.as_string_view());
        if (++header_fragments_ > HTTP2_MAX_CONTINUATION_COUNT) {
            // The bound the server holds a request to as well: a reply that needs more
            // fragments is streaming a header set, not describing a response.
            return ErrorCode::HTTP2_PROTOCOL_ERROR;
        }
        if (!::tinyrpc::http2::internal::has_flag(frame,
                                                  ::tinyrpc::http2::internal::FLAG_END_HEADERS)) {
            return make_ok();
        }
        header_block_open_ = false;
        const auto decoded = decoder_.decode(BufferView(header_block_));
        if (!decoded.has_value()) {
            return ErrorCode::HTTP2_COMPRESSION_ERROR;
        }
        // The first block on a stream is the response head and has to carry `:status`; a block
        // after it is trailers, which by definition carries only regular fields. Treating the
        // two alike is how a client ends up reading `grpc-status` from a head block that refused
        // the call.
        const bool head_block = !reply_headers_seen_;
        reply_headers_seen_ = true;
        bool saw_status = false;
        for (const HeaderField& field : decoded.value()) {
            if (field.name == ":status") {
                if (!head_block) {
                    return ErrorCode::HTTP2_PROTOCOL_ERROR;
                }
                saw_status = true;
                if (field.value != "200") {
                    reply_.status = GrpcStatus::Internal;
                    reply_.status_message = std::string("HTTP status ") + field.value;
                }
                continue;
            }
            if (field.name == "grpc-encoding") {
                // Carried on the head block, because that is where a peer says how it encoded
                // the body it is about to send. A trailer naming it describes nothing this call
                // can still act on.
                if (head_block) {
                    reply_encoding_ = field.value;
                }
                continue;
            }
            if (field.name == "grpc-status") {
                reply_.status = status_from_text(field.value);
                continue;
            }
            if (field.name == "grpc-message") {
                reply_.status_message = decode_grpc_message_text(field.value);
                continue;
            }
            if (field.name == "grpc-status-details-bin") {
                // A `-bin` trailer is base64 so that a protobuf message can travel in a header.
                // A value that does not decode is not a detail this call can be described by,
                // and answering the call as if the trailer were absent would hide a peer that is
                // misencoding from the one place that would notice.
                const auto decoded = base64_decode(field.value, GRPC_STATUS_DETAILS_MAX_BYTES);
                if (!decoded.has_value()) {
                    return decoded.error();
                }
                const auto parsed = parse_grpc_status_details(decoded.value().view());
                if (!parsed.has_value()) {
                    return parsed.error();
                }
                reply_.status_details = parsed.value();
                // Kept in the raw trailer list as well: a caller with its own protobuf runtime
                // reads the same bytes this layer just read, and nothing here is the only copy.
                reply_.trailers.emplace_back(field.name, field.value);
                continue;
            }
            if (::tinyrpc::http2::internal::is_pseudo_header(field.name)) {
                return ErrorCode::HTTP2_PROTOCOL_ERROR;
            }
            if (head_block) {
                continue;  // content-type and the like describe the body, not the call
            }
            reply_.trailers.emplace_back(field.name, field.value);
        }
        if (head_block && !saw_status) {
            return ErrorCode::HTTP2_PROTOCOL_ERROR;
        }
        if (header_block_end_stream_) {
            reply_finished_ = true;
        }
        return make_ok();
    }

    Expected<void> handle_data(const ::tinyrpc::http2::internal::FrameHeader& frame,
                               BufferView payload) {
        if (frame.stream_id != current_stream_id()) {
            // DATA on the connection, or on a stream this client never opened, is not a reply.
            return ErrorCode::HTTP2_PROTOCOL_ERROR;
        }
        // Padding counts against flow control but is not part of the message.
        const auto stripped = ::tinyrpc::http2::internal::data_payload(frame, payload);
        if (!stripped.has_value()) {
            return ErrorCode::HTTP2_MALFORMED_FRAME;
        }
        const BufferView body = stripped.value().data;
        if (body.empty()) {
            if (::tinyrpc::http2::internal::has_flag(frame,
                                                     ::tinyrpc::http2::internal::FLAG_END_STREAM)) {
                reply_finished_ = true;
            }
            return make_ok();
        }
        if (reply_body_.size() + body.size() > options_.max_message_size + GRPC_PREFIX_SIZE) {
            // The declared length is checked again after the stream ends; this is the bound that
            // keeps a peer from filling memory before it gets there.
            send_error_ = ErrorCode::LIMIT_EXCEEDED;
            reply_finished_ = true;
            return make_ok();
        }
        reply_body_.append(body.as_string_view());
        // Return the window at once: this client hands every byte to the caller's message, so
        // there is nothing it could hold back.
        std::string credit;
        credit += ::tinyrpc::http2::internal::make_window_update(
            frame.stream_id, static_cast<std::uint32_t>(payload.size()));
        credit += ::tinyrpc::http2::internal::make_window_update(
            0, static_cast<std::uint32_t>(payload.size()));
        const Expected<void> sent =
            send_all(BufferView(credit), Clock::now() + std::chrono::milliseconds(1000));
        if (!sent) {
            send_error_ = sent.error();
        }
        if (::tinyrpc::http2::internal::has_flag(frame,
                                                 ::tinyrpc::http2::internal::FLAG_END_STREAM)) {
            reply_finished_ = true;
        }
        return make_ok();
    }

    // The stream of the call in flight; the id is claimed before the request is written,
    // which is why it is the last claimed id rather than the next one.
    std::uint32_t current_stream_id() const noexcept { return next_stream_id_ - 2U; }

    static GrpcStatus status_from_text(std::string_view text) noexcept {
        std::uint32_t value = 0;
        if (text.empty() || text.size() > 3) {
            return GrpcStatus::Unknown;
        }
        for (const char character : text) {
            if (character < '0' || character > '9') {
                return GrpcStatus::Unknown;
            }
            value = value * 10U + static_cast<std::uint32_t>(character - '0');
        }
        if (value > static_cast<std::uint32_t>(GrpcStatus::Unauthenticated)) {
            return GrpcStatus::Unknown;
        }
        return static_cast<GrpcStatus>(value);
    }

    ClientOptions options_;
    std::shared_ptr<tls::Context> tls_context_;
    // The [tls] section as handed over. At most one of it and `tls_context_` governs a dial.
    tinyrpc::tls::Assembly tls_;

    // Whether the call in flight is encrypted: `:scheme` and the ALPN expectation both follow it.
    bool tls_active() const noexcept { return tls_.enabled() || tls_context_ != nullptr; }

    // The context handed over directly, in the shape `resolve_tls` takes it.
    tls::Custom custom_layer() const {
        return tls_context_ != nullptr ? tls::Custom::from_context(tls_context_) : tls::Custom{};
    }
    std::unique_ptr<Transport> transport_;
    Buffer incoming_;
    ::tinyrpc::http2::internal::HpackEncoder encoder_;
    ::tinyrpc::http2::internal::HpackDecoder decoder_;
    ::tinyrpc::http2::internal::PeerSettings peer_;
    CallResult reply_;
    std::string reply_body_;
    std::string authority_;
    std::string protocol_;
    std::int64_t conn_send_window_ =
        static_cast<std::int64_t>(::tinyrpc::http2::internal::DEFAULT_INITIAL_WINDOW_SIZE);
    std::int64_t stream_send_window_ =
        static_cast<std::int64_t>(::tinyrpc::http2::internal::DEFAULT_INITIAL_WINDOW_SIZE);
    std::uint32_t next_stream_id_ = 1;
    ErrorCode send_error_ = ErrorCode::OK;
    bool peer_ready_ = false;
    bool reply_finished_ = false;
    // The head block of the reply has arrived; the next HEADERS on this stream is trailers.
    bool reply_headers_seen_ = false;
    // The encoding the peer named for this reply, empty when it sent the body as it is.
    std::string reply_encoding_;
    // A response header block split across CONTINUATION frames is collected here and decoded
    // once END_HEADERS arrives; `header_fragments_` bounds the fragments of one block.
    std::string header_block_;
    std::size_t header_fragments_ = 0;
    bool header_block_open_ = false;
    bool header_block_end_stream_ = false;
};

}  // namespace tinyrpc::http2

#endif  // TINYRPC_HTTP2_CLIENT_HPP