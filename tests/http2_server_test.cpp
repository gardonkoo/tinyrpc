// The HTTP/2 gRPC endpoint, exercised over a real socket by a client that speaks h2c by
// hand: preface, SETTINGS, HEADERS with an HPACK block, one DATA frame. That is the shape
// grpcurl and Envoy arrive in, so the tests drive the same path a foreign client would.
#include "test_socket_compat.hpp"
#include "tinyrpc/http2/server.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <algorithm>
#include <chrono>  // IWYU pragma: keep
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "scripted_transport.hpp"
#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/internal/frame.hpp"
#include "tinyrpc/http2/internal/hpack.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace {

using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::Expected;
using tinyrpc::http2::encode_grpc_message;
using tinyrpc::http2::GRPC_PREFIX_SIZE;
using tinyrpc::http2::GrpcReply;
using tinyrpc::http2::GrpcRequest;
using tinyrpc::http2::GrpcStatus;
using tinyrpc::http2::Http2Server;
using tinyrpc::http2::Setting;
using ::tinyrpc::http2::internal::append_frame;
using ::tinyrpc::http2::internal::append_uint32;
using ::tinyrpc::http2::internal::CLIENT_PREFACE;
using ::tinyrpc::http2::internal::DEFAULT_INITIAL_WINDOW_SIZE;
using ::tinyrpc::http2::internal::DEFAULT_MAX_FRAME_SIZE;
using ::tinyrpc::http2::internal::FLAG_ACK;
using ::tinyrpc::http2::internal::FLAG_END_HEADERS;
using ::tinyrpc::http2::internal::FLAG_END_STREAM;
using ::tinyrpc::http2::internal::FLAG_PADDED;
using ::tinyrpc::http2::internal::FRAME_HEADER_SIZE;
using ::tinyrpc::http2::internal::FrameError;
using ::tinyrpc::http2::internal::FrameHeader;
using ::tinyrpc::http2::internal::FrameType;
using ::tinyrpc::http2::internal::GoAway;
using ::tinyrpc::http2::internal::has_flag;
using ::tinyrpc::http2::internal::header_fragment;
using ::tinyrpc::http2::internal::HpackDecoder;
using ::tinyrpc::http2::internal::HpackEncoder;
using ::tinyrpc::http2::internal::make_goaway;
using ::tinyrpc::http2::internal::make_ping;
using ::tinyrpc::http2::internal::make_rst_stream;
using ::tinyrpc::http2::internal::make_settings_ack;
using ::tinyrpc::http2::internal::make_settings_frame;
using ::tinyrpc::http2::internal::make_window_update;
using ::tinyrpc::http2::internal::MAX_WINDOW_SIZE;
using ::tinyrpc::http2::internal::parse_frame_header;
using ::tinyrpc::http2::internal::parse_goaway;
using ::tinyrpc::http2::internal::parse_rst_stream;
using ::tinyrpc::http2::internal::parse_window_update;
using ::tinyrpc::http2::internal::SETTING_INITIAL_WINDOW_SIZE;
using ::tinyrpc::http2::internal::SETTING_MAX_FRAME_SIZE;

using Fields = std::vector<std::pair<std::string, std::string>>;

// What one call came back with. Trailers-Only replies land in `headers`, because that is
// all the peer sent: one HEADERS frame carrying both the status and the gRPC status.
struct CallResult {
    Fields headers;
    Fields trailers;
    std::string data;
    std::size_t largest_data_frame = 0;
    std::size_t data_frames = 0;
    bool reset = false;
    int reset_code = -1;
    bool goaway = false;
    bool readable = false;
};

const std::string* field_value(const Fields& fields, std::string_view name) {
    for (const auto& [field_name, field_value_text] : fields) {
        if (field_name == name) {
            return &field_value_text;
        }
    }
    return nullptr;
}

std::string field_or(const Fields& fields, std::string_view name, std::string_view fallback) {
    const std::string* value = field_value(fields, name);
    return value == nullptr ? std::string(fallback) : *value;
}

// One frame on its own, for the tests that answer a frame with a verdict instead of a call.
std::string frame_bytes(::tinyrpc::http2::internal::FrameType type, std::uint8_t flags,
                        std::uint32_t stream, std::string_view payload) {
    std::string out;
    ::tinyrpc::http2::internal::append_frame(out, type, flags, stream, payload);
    return out;
}

// A gRPC client small enough to keep in a test, complete enough to be a peer: it acks
// SETTINGS, returns flow control credit, and decodes the reply with the HPACK decoder the
// unit tests already checked against the RFC vectors.
class H2Client {
public:
    explicit H2Client(std::uint16_t port)
        : socket_(tinyrpc::connect_tcp("127.0.0.1", port, 1000)) {}

    bool connected() const { return socket_.has_value(); }

    tinyrpc::NativeSocket fd() const {
        return socket_.has_value() ? socket_->get() : tinyrpc::INVALID_NATIVE_SOCKET;
    }

    bool write_raw(std::string_view bytes) {
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const ssize_t sent = tinyrpc::test::send_bytes(
                fd(), bytes.data() + offset, bytes.size() - offset, tinyrpc::SEND_NO_SIGNAL_FLAGS);
            if (sent > 0) {
                offset += static_cast<std::size_t>(sent);
                continue;
            }
            if (sent < 0 && errno == EINTR) {
                continue;
            }
            if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                // The connection is non blocking, so a request larger than the socket buffer
                // waits here instead of failing the test that sent it.
                pollfd writable{};
                writable.fd = fd();
                writable.events = POLLOUT;
                if (tinyrpc::test::poll(&writable, 1, 2000) <= 0) {
                    return false;
                }
                continue;
            }
            return false;
        }
        return true;
    }

    bool handshake(std::vector<Setting> settings = {}) {
        std::string bytes(::tinyrpc::http2::internal::CLIENT_PREFACE);
        bytes += ::tinyrpc::http2::internal::make_settings_frame(settings, 0);
        if (!write_raw(bytes)) {
            return false;
        }
        ::tinyrpc::http2::internal::FrameHeader header;
        std::string payload;
        if (!read_frame(header, payload)) {
            return false;
        }
        if (header.type != ::tinyrpc::http2::internal::FrameType::Settings ||
            ::tinyrpc::http2::internal::has_flag(header, ::tinyrpc::http2::internal::FLAG_ACK)) {
            return false;
        }
        return write_raw(::tinyrpc::http2::internal::make_settings_ack());
    }

    bool read_frame(::tinyrpc::http2::internal::FrameHeader& header, std::string& payload) {
        if (!fill(::tinyrpc::http2::internal::FRAME_HEADER_SIZE)) {
            return false;
        }
        const auto parsed = ::tinyrpc::http2::internal::parse_frame_header(BufferView(buffer_));
        if (!parsed.has_value()) {
            return false;
        }
        header = parsed.value();
        if (!fill(::tinyrpc::http2::internal::FRAME_HEADER_SIZE + header.length)) {
            return false;
        }
        payload = buffer_.substr(::tinyrpc::http2::internal::FRAME_HEADER_SIZE, header.length);
        buffer_.erase(0, ::tinyrpc::http2::internal::FRAME_HEADER_SIZE + header.length);
        return true;
    }

    // One unary call. `body` is the raw DATA payload, so a test can send a message that is
    // not a well formed length prefixed one. `extra` adds request headers, which is how a
    // test speaks `grpc-encoding` and `grpc-accept-encoding` the way grpcurl does.
    CallResult call(std::string_view path, std::string_view body,
                    std::string_view content_type = "application/grpc", Fields extra = {}) {
        const std::uint32_t stream = next_stream_;
        next_stream_ += 2;
        std::string request;
        const std::string block =
            encoder_.encode(request_fields(path, content_type, "POST", extra));
        ::tinyrpc::http2::internal::append_frame(
            request, ::tinyrpc::http2::internal::FrameType::Headers,
            ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream, block);
        ::tinyrpc::http2::internal::append_frame(
            request, ::tinyrpc::http2::internal::FrameType::Data,
            ::tinyrpc::http2::internal::FLAG_END_STREAM, stream, body);
        CallResult result;
        if (!write_raw(request)) {
            return result;
        }
        return drain(stream);
    }

    // A request goes out and the reply is left in the socket, for a test that needs a call
    // still in flight while something else happens on the server.
    bool send_call(std::string_view path, std::string_view body) {
        const std::uint32_t stream = next_stream_;
        next_stream_ += 2;
        const std::string block = encoder_.encode(request_fields(path, "application/grpc"));
        std::string request;
        ::tinyrpc::http2::internal::append_frame(
            request, ::tinyrpc::http2::internal::FrameType::Headers,
            ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream, block);
        ::tinyrpc::http2::internal::append_frame(
            request, ::tinyrpc::http2::internal::FrameType::Data,
            ::tinyrpc::http2::internal::FLAG_END_STREAM, stream, body);
        return write_raw(request);
    }

    // The same call with the header block split across HEADERS and CONTINUATION, which is
    // what a client does when its header list outgrows one frame.
    CallResult call_with_split_headers(std::string_view path, std::string_view body) {
        const std::uint32_t stream = next_stream_;
        next_stream_ += 2;
        const std::string block = encoder_.encode(request_fields(path, "application/grpc"));
        const std::size_t half = block.size() / 2;
        std::string request;
        ::tinyrpc::http2::internal::append_frame(request,
                                                 ::tinyrpc::http2::internal::FrameType::Headers, 0,
                                                 stream, block.substr(0, half));
        ::tinyrpc::http2::internal::append_frame(
            request, ::tinyrpc::http2::internal::FrameType::Continuation,
            ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream, block.substr(half));
        ::tinyrpc::http2::internal::append_frame(
            request, ::tinyrpc::http2::internal::FrameType::Data,
            ::tinyrpc::http2::internal::FLAG_END_STREAM, stream, body);
        CallResult result;
        if (!write_raw(request)) {
            return result;
        }
        return drain(stream);
    }

    // A stream id nothing has used yet, for a test that builds its own HEADERS or DATA.
    std::uint32_t next_stream() {
        const std::uint32_t stream = next_stream_;
        next_stream_ += 2;
        return stream;
    }

    // The HPACK block a gRPC request would carry, so a hand built HEADERS frame names a
    // method the way a real client does.
    std::string header_block(std::string_view path,
                             std::string_view content_type = "application/grpc",
                             std::string_view method = "POST") {
        return encoder_.encode(request_fields(path, content_type, method));
    }

    // Reads the answer to a hand built request the way call() does.
    CallResult await_reply(std::uint32_t stream) { return drain(stream); }

    // Sends a PING and reports whether the answer was an ACK with the same eight bytes.
    bool ping_round_trip() {
        const std::string ping =
            ::tinyrpc::http2::internal::make_ping(false, {1, 2, 3, 4, 5, 6, 7, 8});
        if (!write_raw(ping)) {
            return false;
        }
        for (;;) {
            ::tinyrpc::http2::internal::FrameHeader header;
            std::string payload;
            if (!read_frame(header, payload)) {
                return false;
            }
            // The server acks our own SETTINGS somewhere after the handshake, and a real
            // client carries on past that rather than mistaking it for the ping answer.
            if (header.type == ::tinyrpc::http2::internal::FrameType::Settings) {
                continue;
            }
            return header.type == ::tinyrpc::http2::internal::FrameType::Ping &&
                   ::tinyrpc::http2::internal::has_flag(header,
                                                        ::tinyrpc::http2::internal::FLAG_ACK) &&
                   payload == std::string("\x01\x02\x03\x04\x05\x06\x07\x08", 8);
        }
    }

    // Reads until the peer hangs up, and reports the GOAWAY that came first: the reason is
    // the assertion in most of the refusal tests, and a bare EOF without one is a finding.
    std::optional<::tinyrpc::http2::internal::GoAway> wait_for_goaway() {
        for (;;) {
            ::tinyrpc::http2::internal::FrameHeader header;
            std::string payload;
            if (!read_frame(header, payload)) {
                return std::nullopt;
            }
            if (header.type != ::tinyrpc::http2::internal::FrameType::GoAway) {
                continue;
            }
            const auto parsed = ::tinyrpc::http2::internal::parse_goaway(BufferView(payload));
            if (!parsed.has_value()) {
                return std::nullopt;
            }
            return parsed.value();
        }
    }

    // True when the peer closed the connection: recv reports EOF within the budget.
    bool saw_eof() {
        for (;;) {
            char chunk[64];
            const ssize_t received = tinyrpc::test::recv_bytes(fd(), chunk, sizeof(chunk), 0);
            if (received == 0) {
                return true;
            }
            if (received > 0) {
                continue;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                pollfd pending{};
                pending.fd = fd();
                pending.events = POLLIN;
                if (tinyrpc::test::poll(&pending, 1, 2000) <= 0) {
                    return false;
                }
                continue;
            }
            return false;
        }
    }

private:
    static Fields request_fields(std::string_view path, std::string_view content_type,
                                 std::string_view method = "POST", Fields extra = {}) {
        Fields fields{{":method", std::string(method)},
                      {":scheme", "http"},
                      {":path", std::string(path)},
                      {":authority", "127.0.0.1"},
                      {"content-type", std::string(content_type)},
                      {"te", "trailers"}};
        for (auto& field : extra) {
            fields.push_back(std::move(field));
        }
        return fields;
    }

    CallResult drain(std::uint32_t stream) {
        CallResult result;
        for (;;) {
            ::tinyrpc::http2::internal::FrameHeader header;
            std::string payload;
            if (!read_frame(header, payload)) {
                return result;
            }
            result.readable = true;
            switch (header.type) {
                case ::tinyrpc::http2::internal::FrameType::Settings:
                    if (!::tinyrpc::http2::internal::has_flag(
                            header, ::tinyrpc::http2::internal::FLAG_ACK)) {
                        (void)write_raw(::tinyrpc::http2::internal::make_settings_ack());
                    }
                    continue;
                case ::tinyrpc::http2::internal::FrameType::WindowUpdate:
                    continue;
                case ::tinyrpc::http2::internal::FrameType::GoAway:
                    result.goaway = true;
                    return result;
                case ::tinyrpc::http2::internal::FrameType::RstStream: {
                    result.reset = true;
                    const auto code =
                        ::tinyrpc::http2::internal::parse_rst_stream(BufferView(payload));
                    if (code.has_value()) {
                        result.reset_code = static_cast<int>(code.value());
                    }
                    return result;
                }
                case ::tinyrpc::http2::internal::FrameType::Headers: {
                    const auto fragment =
                        ::tinyrpc::http2::internal::header_fragment(header, BufferView(payload));
                    if (!fragment.has_value()) {
                        return result;
                    }
                    const auto decoded = decoder_.decode(fragment.value().bytes);
                    if (!decoded.has_value()) {
                        return result;
                    }
                    Fields fields;
                    for (const auto& field : decoded.value()) {
                        fields.emplace_back(field.name, field.value);
                    }
                    if (result.headers.empty()) {
                        result.headers = std::move(fields);
                    } else {
                        result.trailers = std::move(fields);
                    }
                    if (::tinyrpc::http2::internal::has_flag(
                            header, ::tinyrpc::http2::internal::FLAG_END_STREAM)) {
                        return result;
                    }
                    continue;
                }
                case ::tinyrpc::http2::internal::FrameType::Data: {
                    if (header.stream_id != stream) {
                        continue;
                    }
                    result.data.append(payload);
                    ++result.data_frames;
                    result.largest_data_frame = std::max(result.largest_data_frame, payload.size());
                    // Return the credit we just spent, so a reply larger than the initial
                    // 64 KiB window can finish.
                    if (!::tinyrpc::http2::internal::has_flag(
                            header, ::tinyrpc::http2::internal::FLAG_END_STREAM)) {
                        (void)write_raw(::tinyrpc::http2::internal::make_window_update(
                            stream, static_cast<std::uint32_t>(payload.size())));
                        (void)write_raw(::tinyrpc::http2::internal::make_window_update(
                            0, static_cast<std::uint32_t>(payload.size())));
                        continue;
                    }
                    return result;
                }
                default:
                    continue;
            }
        }
    }

    bool fill(std::size_t want) {
        while (buffer_.size() < want) {
            char chunk[4096];
            const ssize_t received = tinyrpc::test::recv_bytes(fd(), chunk, sizeof(chunk), 0);
            if (received > 0) {
                buffer_.append(chunk, static_cast<std::size_t>(received));
                continue;
            }
            if (received == 0) {
                return false;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                pollfd pending{};
                pending.fd = fd();
                pending.events = POLLIN;
                if (tinyrpc::test::poll(&pending, 1, 2000) <= 0) {
                    return false;
                }
                continue;
            }
            return false;
        }
        return true;
    }

    Expected<tinyrpc::FdGuard> socket_;
    ::tinyrpc::http2::internal::HpackDecoder decoder_;
    ::tinyrpc::http2::internal::HpackEncoder encoder_;
    std::string buffer_;
    std::uint32_t next_stream_ = 1;
};

// The GOAWAY this client received, or a failure when it got none. Returning a value rather
// than an optional keeps every assertion below it on plain data: asserting `has_value()` and
// then dereferencing is the pattern the optional-access check cannot follow, and the missing
// frame is the finding in every case that uses this.
::tinyrpc::http2::internal::GoAway require_goaway(H2Client& client) {
    const auto goaway = client.wait_for_goaway();
    if (!goaway.has_value()) {
        ADD_FAILURE() << "the server closed the connection without a GOAWAY";
        return ::tinyrpc::http2::internal::GoAway{};
    }
    return goaway.value();
}

// The reason the server gave before hanging up: the error code is what the peer is supposed
// to learn, so a bare EOF fails the calling test right here.
::tinyrpc::http2::internal::FrameError goaway_error(H2Client& client) {
    return require_goaway(client).error;
}

std::string grpc_body(std::string_view message) {
    return encode_grpc_message(BufferView(message));
}

// Sends a request body in frames inside the peer's 64 KiB flow-control window, reading
// the server's WINDOW_UPDATE frames between batches like a compliant client.
bool send_data_with_credit(H2Client& client, std::uint32_t stream, std::string_view body,
                           bool end_stream) {
    std::int64_t stream_credit = DEFAULT_INITIAL_WINDOW_SIZE;
    std::int64_t connection_credit = DEFAULT_INITIAL_WINDOW_SIZE;
    std::size_t offset = 0;
    while (offset < body.size()) {
        while (stream_credit <= 0 || connection_credit <= 0) {
            FrameHeader header;
            std::string payload;
            if (!client.read_frame(header, payload)) {
                return false;
            }
            if (header.type == FrameType::Settings) {
                continue;
            }
            if (header.type != FrameType::WindowUpdate) {
                if (header.type == FrameType::RstStream || header.type == FrameType::GoAway) {
                    return false;
                }
                continue;
            }
            const auto increment = parse_window_update(BufferView(payload));
            if (!increment.has_value()) {
                return false;
            }
            if (header.stream_id == 0) {
                connection_credit += static_cast<std::int64_t>(increment.value());
            } else if (header.stream_id == stream) {
                stream_credit += static_cast<std::int64_t>(increment.value());
            }
        }
        const auto capacity = static_cast<std::size_t>(std::min(stream_credit, connection_credit));
        const std::size_t chunk = std::min(
            {body.size() - offset, capacity, static_cast<std::size_t>(DEFAULT_MAX_FRAME_SIZE)});
        const bool last = end_stream && offset + chunk == body.size();
        std::string frame;
        append_frame(frame, FrameType::Data, last ? FLAG_END_STREAM : 0, stream,
                     body.substr(offset, chunk));
        if (!client.write_raw(frame)) {
            return false;
        }
        offset += chunk;
        stream_credit -= static_cast<std::int64_t>(chunk);
        connection_credit -= static_cast<std::int64_t>(chunk);
    }
    return true;
}

class Http2ServerTest : public ::testing::Test {
protected:
    // What a caller gets by default; a derived fixture overrides this to change one option.
    virtual Http2Server::Options server_options() { return Http2Server::Options{}; }

    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        server_ = std::make_unique<Http2Server>(reactor_, server_options());
        server_->route("/echo/Echo", [](const GrpcRequest& request) {
            GrpcReply reply;
            reply.message = "echo:" + request.message;
            return reply;
        });
        server_->route("/echo/Fails", [](const GrpcRequest&) {
            GrpcReply reply;
            reply.status = GrpcStatus::PermissionDenied;
            reply.status_message = "not allowed";
            return reply;
        });
        server_->route("/echo/Large", [](const GrpcRequest&) {
            GrpcReply reply;
            reply.message = std::string(100U * 1024U, 'z');
            return reply;
        });
        server_->route("/echo/Meta", [](const GrpcRequest& request) {
            GrpcReply reply;
            reply.message = request.message;
            reply.metadata.emplace_back("x-trace-id", "abc123");
            return reply;
        });
        // The same handler on a route that answers on its first message: the streaming client a
        // reflective call comes from never sends END_STREAM, and this is the switch that lets such
        // a route answer it.
        server_->route_after_first_message("/echo/Eager", [](const GrpcRequest& request) {
            GrpcReply reply;
            reply.message = "echo:" + request.message;
            return reply;
        });
        server_->route("/echo/Throws",
                       [](const GrpcRequest&) -> GrpcReply { throw std::runtime_error("boom"); });
        server_->route("/echo/ThrowsUnknown", [](const GrpcRequest&) -> GrpcReply { throw 42; });
        server_->route("/echo/Rich", [](const GrpcRequest&) {
            GrpcReply reply;
            reply.status = GrpcStatus::PermissionDenied;
            reply.status_message = "not allowed";
            reply.status_details.push_back(
                tinyrpc::http2::GrpcStatusDetail{"type.googleapis.com/tinyrpc.Debug", "why"});
            return reply;
        });
        server_->route("/echo/RichTooLarge", [](const GrpcRequest&) {
            GrpcReply reply;
            reply.status = GrpcStatus::Internal;
            reply.status_message = "boom";
            reply.status_details.push_back(tinyrpc::http2::GrpcStatusDetail{
                "type.googleapis.com/tinyrpc.Debug", std::string(5000, 'x')});
            return reply;
        });
        server_->route("/echo/RichWithMessage", [](const GrpcRequest&) {
            GrpcReply reply;
            reply.status = GrpcStatus::PermissionDenied;
            reply.status_message = "not allowed";
            reply.message = "half an answer";
            reply.status_details.push_back(
                tinyrpc::http2::GrpcStatusDetail{"type.googleapis.com/tinyrpc.Debug", "why"});
            return reply;
        });
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_->stop();
    }

    std::uint16_t port() const { return server_->port(); }

    DefaultReactor reactor_;
    std::unique_ptr<Http2Server> server_;
    std::thread loop_;
};

TEST_F(Http2ServerTest, CountsARejectedAlpnWithTheSideThatRefused) {
    tinyrpc::metrics::Registry registry;
    server_->set_metrics(&registry);
    auto scripted = std::make_unique<tinyrpc::test::ScriptedTransport>();
    scripted->set_negotiated_protocol("http/1.1");
    std::unique_ptr<tinyrpc::Transport> transport = std::move(scripted);

    EXPECT_FALSE(server_->adopt(transport, {}));
    EXPECT_EQ(server_->connection_count(), 0U);

    const std::vector<tinyrpc::metrics::Registry::Sample> samples = registry.snapshot();
    bool found = false;
    for (const auto& sample : samples) {
        if (sample.name != "tinyrpc_tls_alpn_rejections_total") {
            continue;
        }
        found = true;
        EXPECT_EQ(sample.counter, 1U);
        for (const auto& label : sample.labels) {
            if (label.first == "side") {
                EXPECT_EQ(label.second, "server");
            }
            if (label.first == "protocol") {
                EXPECT_EQ(label.second, "http/1.1");
            }
        }
    }
    EXPECT_TRUE(found) << "a refusal must leave a trace an operator can find";
    server_->set_metrics(nullptr);
}

TEST_F(Http2ServerTest, DropsATransportWhoseAlpnIsNotH2) {
    auto scripted = std::make_unique<tinyrpc::test::ScriptedTransport>();
    scripted->set_negotiated_protocol("http/1.1");
    std::unique_ptr<tinyrpc::Transport> transport = std::move(scripted);
    const std::string preloaded(::tinyrpc::http2::internal::CLIENT_PREFACE.substr(0, 4));

    EXPECT_FALSE(server_->adopt(transport, preloaded));
    EXPECT_EQ(server_->connection_count(), 0U) << "no connection is created for a refused ALPN";
    EXPECT_NE(transport, nullptr)
        << "a refused transport stays with the caller, as the contract says";
}

TEST_F(Http2ServerTest, AnswersAUnaryCallWithAMessageAndATrailer) {
    H2Client client(port());
    ASSERT_TRUE(client.connected());
    ASSERT_TRUE(client.handshake()) << "the server must answer the preface with SETTINGS";

    const CallResult result = client.call("/echo/Echo", grpc_body("ping"));
    EXPECT_EQ(field_or(result.headers, ":status", ""), "200");
    EXPECT_EQ(field_or(result.headers, "content-type", ""), "application/grpc");
    ASSERT_GE(result.data.size(), GRPC_PREFIX_SIZE);
    EXPECT_EQ(result.data.substr(GRPC_PREFIX_SIZE), "echo:ping");
    EXPECT_EQ(field_or(result.trailers, "grpc-status", ""), "0")
        << "the status belongs in the trailer, not in the headers";
    EXPECT_EQ(server_->request_count(), 1U);
}

TEST_F(Http2ServerTest, AnswersAnEagerRouteWithoutTheRequestStreamEnding) {
    // The shape grpcurl and grpc-go send a reflective call in: one message, and the stream stays
    // open because the client expects to be able to send another. Nothing here half-closes, so an
    // endpoint that waited for END_STREAM would answer after the idle timeout instead of now.
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    std::string request;
    ::tinyrpc::http2::internal::append_frame(
        request, ::tinyrpc::http2::internal::FrameType::Headers,
        ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream, client.header_block("/echo/Eager"));
    ::tinyrpc::http2::internal::append_frame(request, ::tinyrpc::http2::internal::FrameType::Data,
                                             0, stream, grpc_body("ping"));
    ASSERT_TRUE(client.write_raw(request));

    const CallResult result = client.await_reply(stream);
    EXPECT_EQ(field_or(result.headers, ":status", ""), "200");
    ASSERT_GE(result.data.size(), GRPC_PREFIX_SIZE);
    EXPECT_EQ(result.data.substr(GRPC_PREFIX_SIZE), "echo:ping");
    EXPECT_EQ(field_or(result.trailers, "grpc-status", ""), "0");
    EXPECT_EQ(server_->request_count(), 1U);
}

TEST_F(Http2ServerTest, WaitsForHalfCloseOnARouteThatDidNotAskToAnswerEarly) {
    // The same frames against a plain route: the endpoint reads one message but the call is not
    // over until the peer says so, and the answer arrives when the half-close does. A route that
    // answered early here would be answering a body it had not finished reading.
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    std::string head;
    ::tinyrpc::http2::internal::append_frame(head, ::tinyrpc::http2::internal::FrameType::Headers,
                                             ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream,
                                             client.header_block("/echo/Echo"));
    ::tinyrpc::http2::internal::append_frame(head, ::tinyrpc::http2::internal::FrameType::Data, 0,
                                             stream, grpc_body("ping"));
    ASSERT_TRUE(client.write_raw(head));
    std::string closed;
    ::tinyrpc::http2::internal::append_frame(closed, ::tinyrpc::http2::internal::FrameType::Data,
                                             ::tinyrpc::http2::internal::FLAG_END_STREAM, stream,
                                             std::string());
    ASSERT_TRUE(client.write_raw(closed));

    const CallResult result = client.await_reply(stream);
    ASSERT_GE(result.data.size(), GRPC_PREFIX_SIZE);
    EXPECT_EQ(result.data.substr(GRPC_PREFIX_SIZE), "echo:ping");
    EXPECT_EQ(server_->request_count(), 1U);
}

TEST_F(Http2ServerTest, RefusesAPathNoHandlerOwns) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const CallResult result = client.call("/missing/Method", grpc_body("ping"));
    EXPECT_TRUE(result.reset || !result.trailers.empty() || !result.headers.empty());
    const std::string status =
        field_or(result.trailers, "grpc-status", field_or(result.headers, "grpc-status", ""));
    EXPECT_EQ(status, "12") << "UNIMPLEMENTED is what a gRPC client reads for an unknown method";
    EXPECT_TRUE(result.data.empty());
}

TEST_F(Http2ServerTest, RefusesARequestThatIsNotGrpc) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const CallResult result = client.call("/echo/Echo", grpc_body("ping"), "text/plain");
    EXPECT_EQ(field_or(result.headers, ":status", ""), "415");
    EXPECT_TRUE(result.data.empty());
    EXPECT_TRUE(result.trailers.empty());
}

TEST_F(Http2ServerTest, ReportsAFailingHandlerThroughItsStatus) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const CallResult result = client.call("/echo/Fails", grpc_body("ping"));
    EXPECT_EQ(field_or(result.headers, "grpc-status", ""), "7")
        << "an empty message makes the reply Trailers-Only";
    EXPECT_EQ(field_or(result.headers, "grpc-message", ""), "not allowed");
    EXPECT_TRUE(result.data.empty());
}

TEST_F(Http2ServerTest, AnswersAThrowingHandlerWithInternalAndKeepsTheConnection) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const CallResult failed = client.call("/echo/Throws", grpc_body("ping"));
    EXPECT_EQ(field_or(failed.headers, "grpc-status", ""), "13")
        << "INTERNAL is the status a thrown handler maps to";
    EXPECT_EQ(field_or(failed.headers, "grpc-message", ""), "handler threw an exception");
    EXPECT_TRUE(failed.data.empty());
    EXPECT_EQ(server_->error_count(), 1U);

    const CallResult next = client.call("/echo/Echo", grpc_body("still here"));
    EXPECT_EQ(field_or(next.trailers, "grpc-status", ""), "0");
    ASSERT_GE(next.data.size(), GRPC_PREFIX_SIZE);
    EXPECT_EQ(next.data.substr(GRPC_PREFIX_SIZE), "echo:still here");
}

TEST_F(Http2ServerTest, AnswersANonStandardThrowWithInternal) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const CallResult result = client.call("/echo/ThrowsUnknown", grpc_body("ping"));
    EXPECT_EQ(field_or(result.headers, "grpc-status", ""), "13");
    EXPECT_EQ(field_or(result.headers, "grpc-message", ""), "handler threw an exception");
    EXPECT_TRUE(result.data.empty());
    EXPECT_EQ(server_->error_count(), 1U);
}

// Flow control is judged frame by frame: a DATA frame is measured against its stream's
// receive window and against the connection's. The default 65535-byte windows only close
// on a burst of frames, and how much of a burst one read returns is up to the I/O backend
// (an IOCP completion holds at most 64 KiB); so both windows are configured per server
// here and a single frame is enough to exceed them.
TEST(Http2ServerReceiveWindowTest, RejectsDataBeyondTheConnectionReceiveWindow) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    Http2Server::Options options;
    // A full-size frame fits the stream's own window; the connection runs out first.
    options.initial_stream_window_size = ::tinyrpc::http2::internal::DEFAULT_MAX_FRAME_SIZE;
    options.connection_window_size = 4096U;
    Http2Server server(reactor, options);
    server.route("/echo/Echo", [](const GrpcRequest& request) {
        GrpcReply reply;
        reply.message = request.message;
        return reply;
    });
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    H2Client client(server.port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    std::string bytes;
    ::tinyrpc::http2::internal::append_frame(bytes, ::tinyrpc::http2::internal::FrameType::Headers,
                                             ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream,
                                             client.header_block("/echo/Echo"));
    ::tinyrpc::http2::internal::append_frame(
        bytes, ::tinyrpc::http2::internal::FrameType::Data, 0, stream,
        std::string(::tinyrpc::http2::internal::DEFAULT_MAX_FRAME_SIZE, 'y'));
    ASSERT_TRUE(client.write_raw(bytes));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::FlowControl);
    EXPECT_EQ(server.request_count(), 0U);

    reactor.stop();
    if (loop.joinable()) {
        loop.join();
    }
    server.stop();
}

TEST(Http2ServerReceiveWindowTest, RejectsDataBeyondTheStreamReceiveWindow) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    Http2Server::Options options;
    options.initial_stream_window_size = 4096U;
    Http2Server server(reactor, options);
    server.route("/echo/Echo", [](const GrpcRequest& request) {
        GrpcReply reply;
        reply.message = request.message;
        return reply;
    });
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    H2Client client(server.port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    std::string bytes;
    ::tinyrpc::http2::internal::append_frame(bytes, ::tinyrpc::http2::internal::FrameType::Headers,
                                             ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream,
                                             client.header_block("/echo/Echo"));
    ::tinyrpc::http2::internal::append_frame(bytes, ::tinyrpc::http2::internal::FrameType::Data, 0,
                                             stream, std::string(8192U, 'y'));
    ASSERT_TRUE(client.write_raw(bytes));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::FlowControl);
    EXPECT_EQ(server.request_count(), 0U);

    reactor.stop();
    if (loop.joinable()) {
        loop.join();
    }
    server.stop();
}

TEST_F(Http2ServerTest, AcceptsALargeRequestBodyAcrossFlowControlBatches) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    ASSERT_TRUE(client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::Headers,
                                             ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream,
                                             client.header_block("/echo/Echo"))));
    const std::string message(100U * 1024U - GRPC_PREFIX_SIZE, 'q');
    const std::string body = grpc_body(message);
    ASSERT_TRUE(send_data_with_credit(client, stream, body, true));

    const CallResult result = client.await_reply(stream);
    EXPECT_EQ(field_or(result.trailers, "grpc-status", ""), "0");
    ASSERT_GE(result.data.size(), GRPC_PREFIX_SIZE);
    EXPECT_EQ(result.data.substr(GRPC_PREFIX_SIZE), "echo:" + message);
}

TEST_F(Http2ServerTest, RejectsConnectionWindowUpdateOverflow) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(
        client.write_raw(::tinyrpc::http2::internal::make_window_update(0, MAX_WINDOW_SIZE)));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::FlowControl);
}

TEST_F(Http2ServerTest, RejectsAStreamWindowUpdateOverflowWithoutClosingTheConnection) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    ASSERT_TRUE(client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::Headers,
                                             ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream,
                                             client.header_block("/echo/Echo"))));
    ASSERT_TRUE(
        client.write_raw(::tinyrpc::http2::internal::make_window_update(stream, MAX_WINDOW_SIZE)));
    const CallResult reset = client.await_reply(stream);
    EXPECT_TRUE(reset.reset);
    EXPECT_EQ(reset.reset_code,
              static_cast<int>(::tinyrpc::http2::internal::FrameError::FlowControl));

    const CallResult next = client.call("/echo/Echo", grpc_body("ok"));
    EXPECT_EQ(field_or(next.trailers, "grpc-status", ""), "0");
    ASSERT_GE(next.data.size(), GRPC_PREFIX_SIZE);
    EXPECT_EQ(next.data.substr(GRPC_PREFIX_SIZE), "echo:ok");
}

TEST_F(Http2ServerTest, RejectsInitialWindowSettingsThatPushAStreamOverflow) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    ASSERT_TRUE(client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::Headers,
                                             ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream,
                                             client.header_block("/echo/Echo"))));
    ASSERT_TRUE(client.write_raw(::tinyrpc::http2::internal::make_window_update(
        stream, MAX_WINDOW_SIZE - DEFAULT_INITIAL_WINDOW_SIZE)));
    ASSERT_TRUE(client.write_raw(::tinyrpc::http2::internal::make_settings_frame(
        {{::tinyrpc::http2::internal::SETTING_INITIAL_WINDOW_SIZE, 131072}}, 0)));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::FlowControl);
}

TEST_F(Http2ServerTest, AllowsAStreamWindowToGoNegativeWhenInitialWindowDrops) {
    H2Client client(port());
    ASSERT_TRUE(
        client.handshake({{::tinyrpc::http2::internal::SETTING_INITIAL_WINDOW_SIZE, 1000}}));
    const std::uint32_t stream = client.next_stream();
    std::string request;
    ::tinyrpc::http2::internal::append_frame(
        request, ::tinyrpc::http2::internal::FrameType::Headers,
        ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream, client.header_block("/echo/Large"));
    ::tinyrpc::http2::internal::append_frame(request, ::tinyrpc::http2::internal::FrameType::Data,
                                             ::tinyrpc::http2::internal::FLAG_END_STREAM, stream,
                                             grpc_body("x"));
    ASSERT_TRUE(client.write_raw(request));
    ASSERT_TRUE(client.write_raw(::tinyrpc::http2::internal::make_settings_frame(
        {{::tinyrpc::http2::internal::SETTING_INITIAL_WINDOW_SIZE, 0}}, 0)));
    ASSERT_TRUE(
        client.write_raw(::tinyrpc::http2::internal::make_window_update(stream, 200U * 1024U)));

    const CallResult result = client.await_reply(stream);
    EXPECT_EQ(field_or(result.trailers, "grpc-status", ""), "0");
    ASSERT_GE(result.data.size(), GRPC_PREFIX_SIZE);
    EXPECT_EQ(result.data.substr(GRPC_PREFIX_SIZE), std::string(100U * 1024U, 'z'));
}

TEST_F(Http2ServerTest, RejectsAMessageShorterThanItsPrefix) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const CallResult result = client.call("/echo/Echo", std::string("\0\0", 2));
    const std::string status =
        field_or(result.trailers, "grpc-status", field_or(result.headers, "grpc-status", ""));
    EXPECT_EQ(status, "3") << "INVALID_ARGUMENT, because the prefix cannot be read";
}

TEST_F(Http2ServerTest, ServesSeveralCallsOnOneConnection) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    for (int index = 0; index < 3; ++index) {
        const CallResult result =
            client.call("/echo/Echo", grpc_body("call" + std::to_string(index)));
        EXPECT_EQ(result.data.substr(GRPC_PREFIX_SIZE), "echo:call" + std::to_string(index));
        EXPECT_EQ(field_or(result.trailers, "grpc-status", ""), "0");
    }
    EXPECT_EQ(server_->request_count(), 3U);
}

TEST_F(Http2ServerTest, AcceptsAHeaderBlockSplitAcrossContinuation) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const CallResult result = client.call_with_split_headers("/echo/Echo", grpc_body("split"));
    EXPECT_EQ(result.data.substr(GRPC_PREFIX_SIZE), "echo:split");
    EXPECT_EQ(field_or(result.trailers, "grpc-status", ""), "0");
}

TEST_F(Http2ServerTest, AnswersAPingWithAnAck) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    EXPECT_TRUE(client.ping_round_trip());
}

// RFC 9113 section 10.5: frames that cost more to answer than to send are budgeted per
// window, and a peer that spends a budget is closed with ENHANCE_YOUR_CALM rather than
// answered once more.
TEST_F(Http2ServerTest, ClosesTheConnectionWhenPingsSpendTheBudget) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::string ping =
        frame_bytes(::tinyrpc::http2::internal::FrameType::Ping, 0, 0, "12345678");
    for (std::uint32_t count = 0; count < tinyrpc::HTTP2_MAX_PINGS_PER_WINDOW; ++count) {
        ASSERT_TRUE(client.write_raw(ping));
    }
    const std::uint64_t errors_before = server_->error_count();
    ASSERT_TRUE(client.write_raw(ping));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::EnhanceYourCalm);
    EXPECT_EQ(server_->error_count(), errors_before + 1U);
}

TEST_F(Http2ServerTest, ClosesTheConnectionWhenSettingsSpendTheBudget) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::string settings =
        frame_bytes(::tinyrpc::http2::internal::FrameType::Settings, 0, 0, "");
    // The handshake already carried one SETTINGS frame, so the limit is reached within
    // these writes; a write past the close is allowed to fail.
    for (std::uint32_t count = 0; count <= tinyrpc::HTTP2_MAX_SETTINGS_PER_WINDOW; ++count) {
        if (!client.write_raw(settings)) {
            break;
        }
    }
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::EnhanceYourCalm);
}

// An empty DATA frame at the end of a stream is legitimate; a stream of them only costs
// the receiver a frame header each, so they are budgeted like the frames above.
TEST_F(Http2ServerTest, ClosesTheConnectionWhenEmptyFramesSpendTheBudget) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    ASSERT_TRUE(client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::Headers,
                                             ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream,
                                             client.header_block("/echo/Echo"))));
    const std::string empty =
        frame_bytes(::tinyrpc::http2::internal::FrameType::Data, 0, stream, "");
    for (std::uint32_t count = 0; count < tinyrpc::HTTP2_MAX_EMPTY_FRAMES_PER_WINDOW; ++count) {
        ASSERT_TRUE(client.write_raw(empty));
    }
    ASSERT_TRUE(client.write_raw(empty));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::EnhanceYourCalm);
}

// Acknowledgements answer frames this endpoint sent, so they are not charged to a budget:
// twice the PING limit in acks leaves the connection usable.
TEST_F(Http2ServerTest, ExemptsAckFramesFromTheFrameBudget) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::string ping_ack = frame_bytes(::tinyrpc::http2::internal::FrameType::Ping,
                                             ::tinyrpc::http2::internal::FLAG_ACK, 0, "12345678");
    const std::string settings_ack = frame_bytes(::tinyrpc::http2::internal::FrameType::Settings,
                                                 ::tinyrpc::http2::internal::FLAG_ACK, 0, "");
    for (std::uint32_t count = 0; count < tinyrpc::HTTP2_MAX_PINGS_PER_WINDOW * 2U; ++count) {
        ASSERT_TRUE(client.write_raw(ping_ack));
        ASSERT_TRUE(client.write_raw(settings_ack));
    }
    const CallResult result = client.call("/echo/Echo", grpc_body("still open"));
    EXPECT_EQ(result.data.substr(GRPC_PREFIX_SIZE), "echo:still open");
    EXPECT_EQ(field_or(result.trailers, "grpc-status", ""), "0");
}

// A server whose frame budget window is short enough to roll over inside a test. It gets its
// own fixture because the server is torn down after the reactor stops, in that order.
class FrameBudgetWindowTest : public Http2ServerTest {
protected:
    Http2Server::Options server_options() override {
        Http2Server::Options options;
        options.frame_budget_window_ms = 200;
        return options;
    }
};

// The budget is per window, not per connection: once the window has rolled over the
// counters start again, so a long lived connection is not closed for a lifetime of
// legitimate keepalive traffic.
TEST_F(FrameBudgetWindowTest, StartsTheFrameBudgetOverWhenTheWindowElapses) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::string ping =
        frame_bytes(::tinyrpc::http2::internal::FrameType::Ping, 0, 0, "12345678");
    for (std::uint32_t count = 0; count < tinyrpc::HTTP2_MAX_PINGS_PER_WINDOW; ++count) {
        ASSERT_TRUE(client.write_raw(ping));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    // The frame that would have closed the connection a moment ago is answered now.
    ASSERT_TRUE(client.write_raw(ping));
    const CallResult result = client.call("/echo/Echo", grpc_body("still open"));
    EXPECT_EQ(result.data.substr(GRPC_PREFIX_SIZE), "echo:still open");
    EXPECT_EQ(field_or(result.trailers, "grpc-status", ""), "0");
}

TEST_F(Http2ServerTest, SendsGoAwayWhenThePrefaceIsWrong) {
    H2Client client(port());
    ASSERT_TRUE(client.connected());
    ASSERT_TRUE(client.write_raw("GET / HTTP/1.1\r\nHost: x\r\n\r\n"));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::Protocol)
        << "the peer must be told why, not left with a bare EOF";
    EXPECT_TRUE(client.saw_eof());
}

TEST_F(Http2ServerTest, WritesALargeReplyWithinTheWindowAndTheFrameSize) {
    H2Client client(port());
    // The client asks for 32 KiB frames, so anything above that is the server ignoring the
    // peer's SETTINGS.
    ASSERT_TRUE(client.handshake({{::tinyrpc::http2::internal::SETTING_MAX_FRAME_SIZE, 32768}}));
    const CallResult result = client.call("/echo/Large", grpc_body("go"));
    ASSERT_GE(result.data.size(), GRPC_PREFIX_SIZE);
    EXPECT_EQ(result.data.substr(GRPC_PREFIX_SIZE), std::string(100U * 1024U, 'z'));
    EXPECT_EQ(field_or(result.trailers, "grpc-status", ""), "0");
    EXPECT_GT(result.data_frames, 1U) << "100 KiB cannot fit in one window's worth of frames";
    EXPECT_LE(result.largest_data_frame, 32768U);
}

// A request that never names a method gRPC defines still gets an answer, not a hang.
TEST_F(Http2ServerTest, AnswersAMethodThatIsNotPostWithUnimplemented) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    ASSERT_TRUE(client.write_raw(frame_bytes(
        ::tinyrpc::http2::internal::FrameType::Headers,
        ::tinyrpc::http2::internal::FLAG_END_HEADERS | ::tinyrpc::http2::internal::FLAG_END_STREAM,
        stream, client.header_block("/echo/Echo", "application/grpc", "GET"))));

    const CallResult result = client.await_reply(stream);
    EXPECT_EQ(field_or(result.headers, ":status", ""), "200");
    EXPECT_EQ(field_or(result.headers, "grpc-status", ""), "12");
    EXPECT_EQ(field_or(result.headers, "grpc-message", ""), "gRPC methods answer POST");
    EXPECT_TRUE(result.data.empty());
}

// The prefix is read before the body is measured: the two failures are different statuses.
TEST_F(Http2ServerTest, ReportsAMessageShorterThanItsPrefix) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    std::string body = grpc_body("0123456789");
    body.resize(GRPC_PREFIX_SIZE + 3U);  // the prefix promises ten bytes, three arrive
    const CallResult result = client.call("/echo/Echo", body);
    EXPECT_EQ(field_or(result.headers, "grpc-status", ""), "3");
    EXPECT_EQ(field_or(result.headers, "grpc-message", ""),
              "message shorter than its prefix claims");
    EXPECT_TRUE(result.data.empty());
}

// Whatever a handler puts in the reply metadata reaches the peer as a header.
TEST_F(Http2ServerTest, PassesHandlerMetadataIntoTheReplyHeaders) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const CallResult result = client.call("/echo/Meta", grpc_body("payload"));
    EXPECT_EQ(field_or(result.headers, "x-trace-id", ""), "abc123");
    EXPECT_EQ(result.data.substr(GRPC_PREFIX_SIZE), "payload");
    EXPECT_EQ(field_or(result.trailers, "grpc-status", ""), "0");
}

// A unary call carries one message, no more. Bytes after the one the prefix describes are
// a second message or garbage, and the call is refused before the handler sees anything:
// answering as if the body were the request would tell the peer a concatenated body was
// understood.
TEST_F(Http2ServerTest, RejectsAUnaryBodyWithBytesAfterItsMessage) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    std::string body = grpc_body("exactly");
    body.append("extra", 5U);
    const CallResult result = client.call("/echo/Echo", body);
    EXPECT_EQ(field_or(result.headers, "grpc-status", ""), "3");
    EXPECT_EQ(field_or(result.headers, "grpc-message", ""),
              "message longer than its prefix declares");
    EXPECT_EQ(field_or(result.headers, ":status", ""), "200");
    EXPECT_TRUE(result.data.empty());
}

// Reply metadata is a handler's promise that the entries are valid header fields. One that
// is not -- an uppercase name, a pseudo-header, a field the connection owns, a value with a
// line break -- is dropped with a log line and a count rather than sent, and the rest of
// the reply still reaches the peer.
TEST_F(Http2ServerTest, DropsReplyMetadataThatIsNotAValidHeader) {
    server_->route("/echo/BadMeta", [](const GrpcRequest&) {
        GrpcReply reply;
        reply.message = "kept";
        reply.metadata.emplace_back("X-Upper", "1");
        reply.metadata.emplace_back(":status", "500");
        reply.metadata.emplace_back("connection", "close");
        reply.metadata.emplace_back("content-type", "text/plain");
        reply.metadata.emplace_back("grpc-status", "7");
        reply.metadata.emplace_back("x-line-break", "a\nb");
        reply.metadata.emplace_back("x-padded", " value");
        reply.metadata.emplace_back("", "nameless");
        reply.metadata.emplace_back("x-good", "kept");
        return reply;
    });
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const CallResult baseline = client.call("/echo/Echo", grpc_body("payload"));
    EXPECT_EQ(field_or(baseline.trailers, "grpc-status", ""), "0");
    const std::uint64_t errors_before = server_->error_count();

    const CallResult result = client.call("/echo/BadMeta", grpc_body("payload"));
    EXPECT_EQ(result.data.substr(GRPC_PREFIX_SIZE), "kept");
    EXPECT_EQ(field_or(result.headers, "x-good", ""), "kept");
    EXPECT_EQ(field_or(result.headers, ":status", ""), "200") << "the endpoint's own status wins";
    EXPECT_EQ(field_or(result.headers, "content-type", ""), "application/grpc");
    for (const char* dropped : {"x-upper", "connection", "x-line-break", "x-padded"}) {
        EXPECT_EQ(field_or(result.headers, dropped, "<absent>"), "<absent>") << dropped;
    }
    EXPECT_EQ(result.headers.size(), baseline.headers.size() + 1U)
        << "only the one valid entry reaches the peer";
    EXPECT_EQ(server_->error_count(), errors_before + 8U);
    EXPECT_EQ(field_or(result.trailers, "grpc-status", ""), "0");
}

// The status message is percent-encoded on the wire the way the gRPC wire format asks, so
// a client that decodes the field reads the text the handler wrote.
TEST_F(Http2ServerTest, PercentEncodesTheStatusMessageItSends) {
    server_->route("/echo/Encoded", [](const GrpcRequest&) {
        GrpcReply reply;
        reply.status = GrpcStatus::InvalidArgument;
        reply.status_message = std::string("two\nlines 100% \xC3\xA9");
        return reply;
    });
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const CallResult result = client.call("/echo/Encoded", grpc_body("payload"));
    EXPECT_EQ(field_or(result.headers, "grpc-status", ""), "3");
    EXPECT_EQ(field_or(result.headers, "grpc-message", ""), "two%0Alines 100%25 %C3%A9");
    EXPECT_TRUE(result.data.empty());
}

// From here down: frames that are legal HTTP/2 but wrong for this endpoint. Each one is
// answered with GOAWAY carrying the reason, then a close -- a peer that guessed wrong
// should learn why from the frame rather than from a bare EOF.
TEST_F(Http2ServerTest, RefusesDataOnStreamZero) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(
        client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::Data, 0, 0, "abc")));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::Protocol);
    EXPECT_TRUE(client.saw_eof());
}

TEST_F(Http2ServerTest, RefusesSettingsOnAStream) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(client.write_raw(
        frame_bytes(::tinyrpc::http2::internal::FrameType::Settings, 0, 3, std::string(6, '\0'))));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::Protocol);
}

TEST_F(Http2ServerTest, RefusesASettingsAckThatCarriesAPayload) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::Settings,
                                             ::tinyrpc::http2::internal::FLAG_ACK, 0,
                                             std::string(6, '\0'))));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::Protocol);
}

TEST_F(Http2ServerTest, RefusesASettingsPayloadThatIsNotAFixedMultiple) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(client.write_raw(
        frame_bytes(::tinyrpc::http2::internal::FrameType::Settings, 0, 0, "abc")));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::Protocol);
}

TEST_F(Http2ServerTest, RefusesAPingThatIsNotEightBytes) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(
        client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::Ping, 0, 0, "abcd")));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::FrameSize)
        << "a PING is eight bytes by definition";
}

TEST_F(Http2ServerTest, IgnoresAPingAckItDidNotAskFor) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(
        client.write_raw(::tinyrpc::http2::internal::make_ping(true, {9, 9, 9, 9, 9, 9, 9, 9})));
    EXPECT_TRUE(client.ping_round_trip()) << "an unsolicited ack must not be echoed back";
}

TEST_F(Http2ServerTest, RefusesAWindowUpdateWithoutItsIncrement) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(client.write_raw(
        frame_bytes(::tinyrpc::http2::internal::FrameType::WindowUpdate, 0, 0, "")));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::Protocol);
}

TEST_F(Http2ServerTest, RefusesARstStreamWithoutItsCode) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(client.write_raw(
        frame_bytes(::tinyrpc::http2::internal::FrameType::RstStream, 0, 3, "ab")));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::Protocol);
}

TEST_F(Http2ServerTest, DropsAStreamThePeerResets) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    ASSERT_TRUE(client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::Headers,
                                             ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream,
                                             client.header_block("/echo/Echo"))));
    ASSERT_TRUE(client.write_raw(::tinyrpc::http2::internal::make_rst_stream(
        stream, ::tinyrpc::http2::internal::FrameError::Cancel)));

    const CallResult after = client.call("/echo/Echo", grpc_body("still here"));
    EXPECT_EQ(after.data.substr(GRPC_PREFIX_SIZE), "echo:still here")
        << "the reset took one stream, not the session";
    EXPECT_EQ(server_->error_count(), 1U) << "a stream the peer abandoned is an error to count";
}

TEST_F(Http2ServerTest, RefusesHeadersOnStreamZero) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::Headers,
                                             ::tinyrpc::http2::internal::FLAG_END_HEADERS, 0,
                                             client.header_block("/echo/Echo"))));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::Protocol);
}

TEST_F(Http2ServerTest, RefusesAHeadersFrameWhileAHeaderBlockIsOpen) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    const std::string block = client.header_block("/echo/Echo");
    ASSERT_TRUE(client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::Headers, 0,
                                             stream, block.substr(0, 2))));
    ASSERT_TRUE(client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::Headers,
                                             ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream,
                                             block.substr(2))));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::Protocol)
        << "only CONTINUATION may follow HEADERS";
}

TEST_F(Http2ServerTest, RefusesAStrayContinuation) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::Continuation,
                                             ::tinyrpc::http2::internal::FLAG_END_HEADERS, 1, "")));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::Protocol);
}

TEST_F(Http2ServerTest, RefusesAHeaderBlockSplitIntoTooManyFragments) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    ASSERT_TRUE(client.write_raw(
        frame_bytes(::tinyrpc::http2::internal::FrameType::Headers, 0, stream, "")));
    std::string fragments;
    for (std::size_t index = 0; index < 17; ++index) {
        fragments +=
            frame_bytes(::tinyrpc::http2::internal::FrameType::Continuation, 0, stream, "");
    }
    ASSERT_TRUE(client.write_raw(fragments));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::EnhanceYourCalm)
        << "a block dribbled in one byte per frame is a memory attack, not a header";
}

TEST_F(Http2ServerTest, RefusesAHeaderBlockLargerThanTheLimit) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    ASSERT_TRUE(client.write_raw(
        frame_bytes(::tinyrpc::http2::internal::FrameType::Headers, 0, stream, "")));
    const std::string fragment(16384, 'a');
    std::string fragments;
    for (std::size_t index = 0; index < 5; ++index) {
        fragments +=
            frame_bytes(::tinyrpc::http2::internal::FrameType::Continuation, 0, stream, fragment);
    }
    ASSERT_TRUE(client.write_raw(fragments));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::EnhanceYourCalm)
        << "80 KiB is past what we assemble";
}

TEST_F(Http2ServerTest, RefusesAHeaderBlockThatCannotBeDecoded) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    // 0x80 is an indexed header field with index zero, and there is no entry zero.
    ASSERT_TRUE(client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::Headers,
                                             ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream,
                                             std::string("\x80", 1))));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::Compression);
}

TEST_F(Http2ServerTest, RefusesHeadersWhosePaddingEatsTheBlock) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    // The padding length byte says nine, and only one more byte follows it.
    ASSERT_TRUE(client.write_raw(frame_bytes(
        ::tinyrpc::http2::internal::FrameType::Headers,
        ::tinyrpc::http2::internal::FLAG_END_HEADERS | ::tinyrpc::http2::internal::FLAG_PADDED,
        stream, std::string("\x09x", 2))));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::Protocol);
}

TEST_F(Http2ServerTest, RefusesPushPromiseFromAClient) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::PushPromise, 0,
                                             3, std::string(4, '\0'))));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::Protocol)
        << "pushing is the server's half of the wire";
}

TEST_F(Http2ServerTest, SkipsFramesItDoesNotImplement) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(client.write_raw(
        frame_bytes(::tinyrpc::http2::internal::FrameType::Priority, 0, 1, std::string(5, '\0'))));
    ASSERT_TRUE(client.write_raw(
        frame_bytes(static_cast<::tinyrpc::http2::internal::FrameType>(0x63), 0, 1, "abc")));
    const CallResult result = client.call("/echo/Echo", grpc_body("after"));
    EXPECT_EQ(result.data.substr(GRPC_PREFIX_SIZE), "echo:after")
        << "a frame this endpoint does not care about is skipped, not fatal";
}

TEST_F(Http2ServerTest, ClosesTheConnectionWhenThePeerSaysGoAway) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(client.write_raw(::tinyrpc::http2::internal::make_goaway(
        1, ::tinyrpc::http2::internal::FrameError::NoError, "done")));
    EXPECT_TRUE(client.saw_eof()) << "a peer that is leaving is not kept on the books";
}

// A body is buffered per stream until the call is complete, so there has to be a ceiling.
// The prefix here declares a two byte message, which is inside the message bound, so the only
// thing that can stop this body is the stream's own budget.
TEST_F(Http2ServerTest, RefusesABodyLargerThanAStreamMayCarry) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    ASSERT_TRUE(client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::Headers,
                                             ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream,
                                             client.header_block("/echo/Echo"))));

    std::string body = grpc_body("go");
    body.append(tinyrpc::HTTP2_MAX_STREAM_BODY_SIZE + 1U - body.size(), 'x');
    ASSERT_EQ(body.size(), tinyrpc::HTTP2_MAX_STREAM_BODY_SIZE + 1U);
    ASSERT_TRUE(send_data_with_credit(client, stream, body, false));

    const CallResult result = client.await_reply(stream);
    EXPECT_TRUE(result.reset) << "the stream is dropped rather than buffered without a ceiling";
    EXPECT_EQ(result.reset_code,
              static_cast<int>(::tinyrpc::http2::internal::FrameError::EnhanceYourCalm));
}

// A SETTINGS frame that raises the initial window applies to every stream already open.
TEST_F(Http2ServerTest, AppliesAnInitialWindowSizeChangeToOpenStreams) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    ASSERT_TRUE(client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::Headers,
                                             ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream,
                                             client.header_block("/echo/Echo"))));
    ASSERT_TRUE(client.write_raw(::tinyrpc::http2::internal::make_settings_frame(
        {{::tinyrpc::http2::internal::SETTING_INITIAL_WINDOW_SIZE, 131072}}, 0)));

    std::string request;
    ::tinyrpc::http2::internal::append_frame(request, ::tinyrpc::http2::internal::FrameType::Data,
                                             ::tinyrpc::http2::internal::FLAG_END_STREAM, stream,
                                             grpc_body("wider"));
    ASSERT_TRUE(client.write_raw(request));

    const CallResult result = client.await_reply(stream);
    EXPECT_EQ(result.data.substr(GRPC_PREFIX_SIZE), "echo:wider")
        << "the stream opened before the SETTINGS still gets its reply";
    EXPECT_EQ(field_or(result.trailers, "grpc-status", ""), "0");
}

// PADDED is not defined for CONTINUATION (RFC 9113 section 6.10): the bit is an undefined
// flag the endpoint ignores rather than reads as a padding length that would eat the block.
TEST_F(Http2ServerTest, IgnoresThePaddedFlagOnAContinuation) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    const std::string block = client.header_block("/echo/Echo");
    const std::size_t half = block.size() / 2;
    std::string request;
    ::tinyrpc::http2::internal::append_frame(
        request, ::tinyrpc::http2::internal::FrameType::Headers, 0, stream, block.substr(0, half));
    ::tinyrpc::http2::internal::append_frame(
        request, ::tinyrpc::http2::internal::FrameType::Continuation,
        ::tinyrpc::http2::internal::FLAG_END_HEADERS | ::tinyrpc::http2::internal::FLAG_PADDED,
        stream, block.substr(half));
    ::tinyrpc::http2::internal::append_frame(request, ::tinyrpc::http2::internal::FrameType::Data,
                                             ::tinyrpc::http2::internal::FLAG_END_STREAM, stream,
                                             grpc_body("padded flag"));
    ASSERT_TRUE(client.write_raw(request));

    const CallResult result = client.await_reply(stream);
    EXPECT_EQ(result.data.substr(GRPC_PREFIX_SIZE), "echo:padded flag")
        << "the whole CONTINUATION payload is HPACK, whatever flags it carries";
    EXPECT_EQ(field_or(result.trailers, "grpc-status", ""), "0");
}

// DATA padding counts against flow control but is not request body (RFC 9113 section 6.9.1).
TEST_F(Http2ServerTest, AnswersARequestWhoseDataCarriesPadding) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    std::string request;
    ::tinyrpc::http2::internal::append_frame(
        request, ::tinyrpc::http2::internal::FrameType::Headers,
        ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream, client.header_block("/echo/Echo"));
    std::string payload(1, '\x04');
    payload += grpc_body("padded body");
    payload.append(4, '\0');
    ::tinyrpc::http2::internal::append_frame(
        request, ::tinyrpc::http2::internal::FrameType::Data,
        ::tinyrpc::http2::internal::FLAG_END_STREAM | ::tinyrpc::http2::internal::FLAG_PADDED,
        stream, payload);
    ASSERT_TRUE(client.write_raw(request));

    const CallResult result = client.await_reply(stream);
    EXPECT_EQ(result.data.substr(GRPC_PREFIX_SIZE), "echo:padded body")
        << "only the bytes between the pad length and the padding are the message";
    EXPECT_EQ(field_or(result.trailers, "grpc-status", ""), "0");
}

TEST_F(Http2ServerTest, RefusesDataWhosePaddingEatsTheBody) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    ASSERT_TRUE(client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::Headers,
                                             ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream,
                                             client.header_block("/echo/Echo"))));
    // The padding length byte announces nine bytes of padding behind a one byte payload.
    ASSERT_TRUE(client.write_raw(frame_bytes(
        ::tinyrpc::http2::internal::FrameType::Data,
        ::tinyrpc::http2::internal::FLAG_END_STREAM | ::tinyrpc::http2::internal::FLAG_PADDED,
        stream, std::string("\x09x", 2))));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::Protocol);
}

TEST_F(Http2ServerTest, RefusesAPingOnAStream) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    ASSERT_TRUE(client.write_raw(
        frame_bytes(::tinyrpc::http2::internal::FrameType::Ping, 0, stream, std::string(8, '\0'))));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::Protocol)
        << "a PING belongs to the connection, never to one stream";
}

TEST_F(Http2ServerTest, RefusesAPriorityFrameOnStreamZero) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(client.write_raw(
        frame_bytes(::tinyrpc::http2::internal::FrameType::Priority, 0, 0, std::string(5, '\0'))));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::Protocol);
}

TEST_F(Http2ServerTest, RefusesAPriorityFrameInsideAHeaderBlock) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    const std::string block = client.header_block("/echo/Echo");
    const std::size_t half = block.size() / 2;
    std::string request;
    ::tinyrpc::http2::internal::append_frame(
        request, ::tinyrpc::http2::internal::FrameType::Headers, 0, stream, block.substr(0, half));
    ::tinyrpc::http2::internal::append_frame(
        request, ::tinyrpc::http2::internal::FrameType::Priority, 0, stream, std::string(5, '\0'));
    ASSERT_TRUE(client.write_raw(request));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::Protocol)
        << "nothing may interleave with the frames of one header block";
}

// A PRIORITY frame of another length is a stream error: the connection stays up.
TEST_F(Http2ServerTest, ResetsAStreamForAPriorityFrameWithoutFiveBytes) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    ASSERT_TRUE(client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::Priority, 0,
                                             stream, std::string(4, '\0'))));
    const CallResult reset = client.await_reply(stream);
    EXPECT_TRUE(reset.reset) << "a PRIORITY frame with another length ends its stream";
    EXPECT_EQ(reset.reset_code,
              static_cast<int>(::tinyrpc::http2::internal::FrameError::FrameSize));

    const CallResult after = client.call("/echo/Echo", grpc_body("still here"));
    EXPECT_EQ(after.data.substr(GRPC_PREFIX_SIZE), "echo:still here")
        << "the frame described one stream, so only that stream is reset";
}

TEST_F(Http2ServerTest, ResetsAStreamWhosePriorityDependsOnItself) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    // Dependency on the stream's own identifier, which RFC 9113 section 5.3.1 forbids.
    std::string dependency;
    ::tinyrpc::http2::internal::append_uint32(dependency, stream);
    dependency.push_back('\x10');
    ASSERT_TRUE(client.write_raw(
        frame_bytes(::tinyrpc::http2::internal::FrameType::Priority, 0, stream, dependency)));
    const CallResult reset = client.await_reply(stream);
    EXPECT_TRUE(reset.reset);
    EXPECT_EQ(reset.reset_code, static_cast<int>(::tinyrpc::http2::internal::FrameError::Protocol));

    const CallResult after = client.call("/echo/Echo", grpc_body("still here"));
    EXPECT_EQ(after.data.substr(GRPC_PREFIX_SIZE), "echo:still here")
        << "a self dependency is the stream's own fault, not the connection's";
}

// A HEADERS frame whose priority block names its own stream: the block is still decoded
// so the HPACK state stays in sync, and then the stream alone is reset.
TEST_F(Http2ServerTest, ResetsAStreamWhoseHeadersDependOnThemselves) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    std::string payload;
    ::tinyrpc::http2::internal::append_uint32(payload, stream);
    payload.push_back('\x10');
    payload += client.header_block("/echo/Echo");
    ASSERT_TRUE(client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::Headers,
                                             ::tinyrpc::http2::internal::FLAG_END_HEADERS |
                                                 ::tinyrpc::http2::internal::FLAG_END_STREAM |
                                                 ::tinyrpc::http2::internal::FLAG_PRIORITY,
                                             stream, payload)));
    const CallResult reset = client.await_reply(stream);
    EXPECT_TRUE(reset.reset);
    EXPECT_EQ(reset.reset_code, static_cast<int>(::tinyrpc::http2::internal::FrameError::Protocol));
    EXPECT_EQ(server_->request_count(), 0U) << "the reset stream never reached a handler";

    const CallResult after = client.call("/echo/Echo", grpc_body("still here"));
    EXPECT_EQ(after.data.substr(GRPC_PREFIX_SIZE), "echo:still here")
        << "the block was decoded before the reset, so the next request is still in sync";
}

TEST_F(Http2ServerTest, AnswersARequestThatNeverSendsABody) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t stream = client.next_stream();
    ASSERT_TRUE(client.write_raw(frame_bytes(
        ::tinyrpc::http2::internal::FrameType::Headers,
        ::tinyrpc::http2::internal::FLAG_END_HEADERS | ::tinyrpc::http2::internal::FLAG_END_STREAM,
        stream, client.header_block("/echo/Echo"))));

    const CallResult result = client.await_reply(stream);
    EXPECT_EQ(field_or(result.headers, "grpc-status", ""), "3")
        << "an empty body has no five byte prefix, which is INVALID_ARGUMENT";
    EXPECT_TRUE(result.data.empty());
}

TEST_F(Http2ServerTest, RefusesAFrameLargerThanTheAdvertisedSize) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(client.write_raw(
        frame_bytes(::tinyrpc::http2::internal::FrameType::Data, 0, 1, std::string(16385, 'x'))));
    EXPECT_EQ(goaway_error(client), ::tinyrpc::http2::internal::FrameError::FrameSize)
        << "one byte over the 16 KiB this endpoint advertises";
}

// The idle clock is the only source of time on this endpoint, so it gets its own server: the
// fixture's default is the deployment value, and a test cannot wait sixty seconds.
TEST(Http2ServerIdleTest, ClosesAConnectionThatGoesQuiet) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    Http2Server::Options options;
    options.idle_timeout_ms = 200;
    Http2Server server(reactor, options);
    server.route("/echo/Echo", [](const GrpcRequest& request) {
        GrpcReply reply;
        reply.message = request.message;
        return reply;
    });
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    H2Client client(server.port());
    ASSERT_TRUE(client.handshake());
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    EXPECT_TRUE(client.saw_eof()) << "a quiet connection is closed, not left parked";
    std::size_t live = server.connection_count();
    for (int attempt = 0; attempt < 50 && live != 0; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        live = server.connection_count();
    }
    EXPECT_EQ(live, 0U);

    reactor.stop();
    if (loop.joinable()) {
        loop.join();
    }
    server.stop();
}

// The stream ceiling is negotiated per server, so it gets its own instance: the fixture
// advertises the deployment value.
TEST(Http2ServerStreamLimitTest, RefusesAStreamBeyondTheConcurrencyLimit) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    Http2Server::Options options;
    options.max_concurrent_streams = 1;
    Http2Server server(reactor, options);
    server.route("/echo/Echo", [](const GrpcRequest& request) {
        GrpcReply reply;
        reply.message = request.message;
        return reply;
    });
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    H2Client client(server.port());
    ASSERT_TRUE(client.handshake());
    const std::uint32_t first = client.next_stream();
    ASSERT_TRUE(client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::Headers,
                                             ::tinyrpc::http2::internal::FLAG_END_HEADERS, first,
                                             client.header_block("/echo/Echo"))));
    const std::uint32_t second = client.next_stream();
    ASSERT_TRUE(client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::Headers,
                                             ::tinyrpc::http2::internal::FLAG_END_HEADERS, second,
                                             client.header_block("/echo/Echo"))));

    const CallResult refused = client.await_reply(second);
    EXPECT_TRUE(refused.reset) << "the second stream is refused, not queued behind the first";
    EXPECT_EQ(refused.reset_code,
              static_cast<int>(::tinyrpc::http2::internal::FrameError::RefusedStream));
    EXPECT_EQ(server.error_count(), 1U);
    EXPECT_EQ(server.connection_count(), 1U) << "refusing a stream is not a reason to hang up";

    reactor.stop();
    if (loop.joinable()) {
        loop.join();
    }
    server.stop();
}

// A drain is the protocol's own goodbye: the peer is told which stream was the last this
// endpoint will answer, so it can move anything later to another endpoint instead of
// retrying into a server that is leaving.
TEST_F(Http2ServerTest, DrainSendsGoAwayNamingTheLastStreamAnswered) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const CallResult answered = client.call("/echo/Echo", grpc_body("one"));
    ASSERT_TRUE(answered.readable);

    server_->drain(std::chrono::milliseconds(2000));

    EXPECT_TRUE(server_->draining());
    EXPECT_EQ(server_->open_stream_count(), 0U) << "the call that was in flight is finished";
    const ::tinyrpc::http2::internal::GoAway goaway = require_goaway(client);
    EXPECT_EQ(goaway.error, ::tinyrpc::http2::internal::FrameError::NoError)
        << "leaving is not an error";
    EXPECT_EQ(goaway.last_stream_id, 1U) << "the answered call is the last one promised";
    EXPECT_EQ(server_->connection_count(), 1U) << "the socket is stop()'s to close";
}

// Nothing in flight: the announcement is the whole goodbye, and the id it carries is zero,
// because no stream was answered.
TEST_F(Http2ServerTest, DrainSendsGoAwayToAnIdleConnection) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());

    server_->drain(std::chrono::milliseconds(2000));

    const ::tinyrpc::http2::internal::GoAway goaway = require_goaway(client);
    EXPECT_EQ(goaway.last_stream_id, 0U);
    EXPECT_EQ(server_->open_stream_count(), 0U);
}

// What a drain has to wait for is a call still in flight -- here a reply larger than the
// peer's window, held by flow control. The wait is bounded by the grace, and the stream it
// could not finish is left counted for the caller to log rather than dropped silently.
TEST_F(Http2ServerTest, DrainWaitsForACallThatIsStillWriting) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    // 100 KiB of reply against the 64 KiB the peer granted: the rest stays in the server.
    ASSERT_TRUE(client.send_call("/echo/Large", grpc_body("x")));
    for (int i = 0; i < 200 && server_->open_stream_count() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_EQ(server_->open_stream_count(), 1U) << "the call is in flight, held by the window";

    const auto before = std::chrono::steady_clock::now();
    server_->drain(std::chrono::milliseconds(150));
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - before)
                            .count();

    EXPECT_GE(waited, 140) << "a drain waits for the call rather than cutting it short";
    EXPECT_EQ(server_->open_stream_count(), 1U) << "the call outlived its grace, and is reported";
    EXPECT_TRUE(server_->draining());
}

// After the GOAWAY, a stream above the id it named is work the peer was told not to expect.
// REFUSED_STREAM is the answer that says "this never ran, send it somewhere else".
TEST_F(Http2ServerTest, RefusesAStreamOpenedAfterTheGoAway) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const CallResult answered = client.call("/echo/Echo", grpc_body("one"));
    ASSERT_TRUE(answered.readable);
    server_->drain(std::chrono::milliseconds(2000));
    const ::tinyrpc::http2::internal::GoAway goaway = require_goaway(client);

    const std::uint32_t stream = client.next_stream();
    ASSERT_TRUE(client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::Headers,
                                             ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream,
                                             client.header_block("/echo/Echo"))));
    ASSERT_TRUE(client.write_raw(frame_bytes(::tinyrpc::http2::internal::FrameType::Data,
                                             ::tinyrpc::http2::internal::FLAG_END_STREAM, stream,
                                             grpc_body("two"))));

    const CallResult refused = client.await_reply(stream);
    EXPECT_TRUE(refused.reset) << "a stream past the GOAWAY is refused, not served";
    EXPECT_EQ(refused.reset_code,
              static_cast<int>(::tinyrpc::http2::internal::FrameError::RefusedStream));
}

// A compressor whose only qualification is being reversible, so the endpoint's plumbing is
// exercised without making this binary depend on the optional compression component. The block
// is a four byte big endian original length followed by the bytes xored with 0x5A: enough for a
// decoder to bound what it expands into, and to refuse a block that lies about its own size,
// which is all the endpoint asks of a compressor.
std::string xor_block(std::string_view plain) {
    std::string block;
    const std::uint32_t length = static_cast<std::uint32_t>(plain.size());
    block.push_back(static_cast<char>((length >> 24U) & 0xFFU));
    block.push_back(static_cast<char>((length >> 16U) & 0xFFU));
    block.push_back(static_cast<char>((length >> 8U) & 0xFFU));
    block.push_back(static_cast<char>(length & 0xFFU));
    for (const char ch : plain) {
        block.push_back(static_cast<char>(ch ^ 0x5A));
    }
    return block;
}

std::string unxor_block(std::string_view block) {
    std::string plain;
    for (std::size_t index = 4; index < block.size(); ++index) {
        plain.push_back(static_cast<char>(block[index] ^ 0x5A));
    }
    return plain;
}

class XorCompressor final : public tinyrpc::codec::Compressor {
public:
    tinyrpc::Expected<void> compress(BufferView input, tinyrpc::Buffer& output) const override {
        if (input.empty()) {
            return tinyrpc::ErrorCode::INVALID_ARGUMENT;
        }
        output.clear();
        output.append(BufferView(xor_block(input.as_string_view())));
        return tinyrpc::make_ok();
    }

    tinyrpc::Expected<void> decompress(BufferView input, std::size_t bound,
                                       tinyrpc::Buffer& output) const override {
        if (input.size() < 4) {
            return tinyrpc::ErrorCode::MALFORMED_FRAME;
        }
        const std::string_view bytes = input.as_string_view();
        const auto declared =
            (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[0])) << 24U) |
            (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[1])) << 16U) |
            (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[2])) << 8U) |
            static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[3]));
        if (declared > bound) {
            return tinyrpc::ErrorCode::LIMIT_EXCEEDED;
        }
        if (bytes.size() - 4 != declared) {
            return tinyrpc::ErrorCode::MALFORMED_FRAME;
        }
        output.clear();
        output.append(BufferView(unxor_block(bytes)));
        return tinyrpc::make_ok();
    }

    std::optional<std::size_t> declared_size(BufferView input) const noexcept override {
        if (input.size() < 4) {
            return std::nullopt;
        }
        const std::string_view bytes = input.as_string_view();
        return static_cast<std::size_t>(
            (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[0])) << 24U) |
            (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[1])) << 16U) |
            (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[2])) << 8U) |
            static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[3])));
    }

    std::uint32_t feature() const noexcept override { return 0; }

    std::string_view suffix() const noexcept override { return ".xor"; }
};

// The same endpoint with one payload encoding attached, which is what a deployment behind
// grpcurl configures.
class GrpcCompressionServerTest : public Http2ServerTest {
protected:
    Http2Server::Options server_options() override {
        Http2Server::Options options;
        options.grpc_compression.encoding = "xor";
        options.grpc_compression.compressor = std::make_shared<XorCompressor>();
        return options;
    }
};

TEST_F(GrpcCompressionServerTest, DecodesACompressedRequestBeforeTheHandler) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());

    const std::string block = xor_block("ping");
    const CallResult result =
        client.call("/echo/Echo", encode_grpc_message(BufferView(block), true), "application/grpc",
                    {{"grpc-encoding", "xor"}, {"grpc-accept-encoding", "xor"}});
    ASSERT_GE(result.data.size(), GRPC_PREFIX_SIZE);
    EXPECT_EQ(result.data.substr(GRPC_PREFIX_SIZE), "echo:ping")
        << "the handler must see the message, not the block";
    EXPECT_EQ(field_or(result.headers, "grpc-encoding", ""), "identity")
        << "a reply below the threshold is not worth the wrapper";
    EXPECT_EQ(field_or(result.trailers, "grpc-status", ""), "0");
}

TEST_F(GrpcCompressionServerTest, CompressesAReplyTheCallerAccepts) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());

    const CallResult result = client.call("/echo/Large", grpc_body("go"), "application/grpc",
                                          {{"grpc-accept-encoding", "identity, xor"}});
    ASSERT_GE(result.data.size(), GRPC_PREFIX_SIZE);
    EXPECT_EQ(field_or(result.headers, "grpc-encoding", ""), "xor");
    EXPECT_EQ(result.data[0], '\x01') << "the flag and the header are one statement";
    const auto prefix = tinyrpc::http2::parse_grpc_prefix(BufferView(result.data));
    ASSERT_TRUE(prefix.has_value());
    ASSERT_EQ(prefix.value().length, result.data.size() - GRPC_PREFIX_SIZE);
    EXPECT_EQ(unxor_block(result.data.substr(GRPC_PREFIX_SIZE, prefix.value().length)),
              std::string(100U * 1024U, 'z'));
    EXPECT_EQ(field_or(result.trailers, "grpc-status", ""), "0");
}

TEST_F(GrpcCompressionServerTest, KeepsAReplyPlainWhenTheCallerCannotTakeIt) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());

    const CallResult result = client.call("/echo/Large", grpc_body("go"));
    ASSERT_GE(result.data.size(), GRPC_PREFIX_SIZE);
    EXPECT_EQ(field_or(result.headers, "grpc-encoding", ""), "identity");
    EXPECT_EQ(result.data[0], '\0');
    EXPECT_EQ(result.data.substr(GRPC_PREFIX_SIZE), std::string(100U * 1024U, 'z'));
}

TEST_F(GrpcCompressionServerTest, AnswersResourceExhaustedWhenABlockExpandsTooFar) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());

    // The block's own header claims one byte more than a message may hold, and the wire length
    // is honest about the four bytes it actually carries -- which is the peer claiming an
    // expansion the receiver refuses to allocate.
    const std::uint32_t declared =
        static_cast<std::uint32_t>(tinyrpc::http2::GRPC_MESSAGE_LIMIT) + 1U;
    std::string block;
    block.push_back(static_cast<char>((declared >> 24U) & 0xFFU));
    block.push_back(static_cast<char>((declared >> 16U) & 0xFFU));
    block.push_back(static_cast<char>((declared >> 8U) & 0xFFU));
    block.push_back(static_cast<char>(declared & 0xFFU));

    const CallResult result =
        client.call("/echo/Echo", encode_grpc_message(BufferView(block), true), "application/grpc",
                    {{"grpc-encoding", "xor"}});
    EXPECT_EQ(field_or(result.headers, "grpc-status", ""),
              std::to_string(static_cast<int>(GrpcStatus::ResourceExhausted)));
    EXPECT_TRUE(result.data.empty()) << "a refusal before the handler produces no message";
}

// An endpoint that speaks no compression keeps the old answer for a compressed body -- and now
// says which of the two reasons applies, because a peer that named an encoding should be told
// the feature is missing rather than that its request was malformed.
TEST_F(Http2ServerTest, RefusesACompressedRequestAtAnEndpointWithoutCompression) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());

    const std::string block = xor_block("ping");
    const std::string framed = encode_grpc_message(BufferView(block), true);

    const CallResult unnamed = client.call("/echo/Echo", framed);
    EXPECT_EQ(field_or(unnamed.headers, "grpc-status", ""),
              std::to_string(static_cast<int>(GrpcStatus::InvalidArgument)))
        << "a compressed flag with no usable encoding is the peer contradicting itself";

    const CallResult named =
        client.call("/echo/Echo", framed, "application/grpc", {{"grpc-encoding", "gzip"}});
    EXPECT_EQ(field_or(named.headers, "grpc-status", ""),
              std::to_string(static_cast<int>(GrpcStatus::Unimplemented)))
        << "an encoding this build does not have is a missing feature, not a bad request";

    // The same endpoint still answers a plain message, so the refusal is about compression and
    // not about the call.
    const CallResult plain = client.call("/echo/Echo", grpc_body("ping"));
    EXPECT_EQ(field_or(plain.trailers, "grpc-status", ""), "0");
}

// A handler that has something structured to say about a failure sends it in the details
// trailer: base64 of a `google.rpc.Status`, which is what a peer that reads `grpc-status` and a
// peer that reads the Status both get an answer from.
TEST_F(Http2ServerTest, SendsTheRichStatusTheHandlerGaveIt) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());

    // A Trailers-Only reply still carries the Status: it is the same answer in one frame.
    const CallResult result = client.call("/echo/Rich", grpc_body("x"));
    const std::string* trailer = field_value(result.headers, "grpc-status-details-bin");
    ASSERT_NE(trailer, nullptr);
    const auto decoded =
        tinyrpc::base64_decode(*trailer, tinyrpc::http2::GRPC_STATUS_DETAILS_MAX_BYTES);
    ASSERT_TRUE(decoded.has_value());
    const auto parsed = tinyrpc::http2::parse_grpc_status_details(decoded.value().view());
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(field_or(result.headers, "grpc-status", ""), "7");
    EXPECT_EQ(parsed.value().code, GrpcStatus::PermissionDenied);
    EXPECT_EQ(parsed.value().message, "not allowed");
    ASSERT_EQ(parsed.value().details.size(), 1U);
    EXPECT_EQ(parsed.value().details[0].type_url, "type.googleapis.com/tinyrpc.Debug");
    EXPECT_EQ(parsed.value().details[0].value, "why");
}

// The same Status on the other shape: a reply that produced a message keeps its trailers in the
// trailing HEADERS block, and the details travel with them rather than with the head.
TEST_F(Http2ServerTest, SendsTheRichStatusInTheTrailingBlockOfAMessageReply) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());

    const CallResult result = client.call("/echo/RichWithMessage", grpc_body("x"));
    ASSERT_GE(result.data.size(), GRPC_PREFIX_SIZE);
    EXPECT_EQ(result.data.substr(GRPC_PREFIX_SIZE), "half an answer");
    const std::string* trailer = field_value(result.trailers, "grpc-status-details-bin");
    ASSERT_NE(trailer, nullptr) << "the details belong to the trailer, not to the head block";
    EXPECT_EQ(field_value(result.headers, "grpc-status-details-bin"), nullptr);
    EXPECT_EQ(field_or(result.trailers, "grpc-status", ""), "7");
}

// A Status past the budget is dropped whole and counted, because the code and the message are
// still a complete answer while a truncated protobuf is a different, wrong one.
TEST_F(Http2ServerTest, DropsARichStatusPastTheBudgetAndKeepsTheStatus) {
    H2Client client(port());
    ASSERT_TRUE(client.handshake());
    const std::uint64_t before = server_->error_count();

    const CallResult result = client.call("/echo/RichTooLarge", grpc_body("x"));
    EXPECT_EQ(field_or(result.headers, "grpc-status", ""), "13");
    EXPECT_EQ(field_or(result.headers, "grpc-message", ""), "boom");
    EXPECT_EQ(field_value(result.headers, "grpc-status-details-bin"), nullptr);
    EXPECT_GT(server_->error_count(), before) << "the drop is a finding, not a silence";
}

}  // namespace
