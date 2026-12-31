// The HTTP/2 client, against the server in this tree: a real socket, a real preface exchange,
// and messages large enough to need flow control in both directions.
//
// The last three cases are the ones that matter to an operator: a bridge that reaches the same
// handler table as the native protocol, one that refuses a service it cannot serve
// synchronously, and one that carries the credential the interceptor chain was configured with.
#include "test_socket_compat.hpp"
#include "tinyrpc/http2/client.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <cerrno>  // IWYU pragma: keep

#include "reactor_loop.hpp"

#include "tinyrpc/compress/registry.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/grpc_encoding.hpp"
#include "tinyrpc/http2/internal/frame.hpp"
#include "tinyrpc/http2/internal/grpc_timeout.hpp"
#include "tinyrpc/http2/internal/hpack.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/rpc/grpc_bridge.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace {

using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::Expected;
using tinyrpc::http2::Client;
using tinyrpc::http2::ClientOptions;
using tinyrpc::http2::GrpcReply;
using tinyrpc::http2::GrpcRequest;
using tinyrpc::http2::GrpcStatus;
using tinyrpc::http2::Http2Server;
using tinyrpc::http2::internal::FLAG_ACK;
using tinyrpc::http2::internal::FLAG_END_HEADERS;
using tinyrpc::http2::internal::FLAG_END_STREAM;
using tinyrpc::http2::internal::FLAG_PADDED;
using tinyrpc::http2::internal::FrameType;
using tinyrpc::rpc::RpcServer;

std::string frame_bytes(FrameType type, std::uint8_t flags, std::uint32_t stream,
                        std::string_view payload) {
    std::string out;
    tinyrpc::http2::internal::append_frame(out, type, flags, stream, payload);
    return out;
}

// The header fields a gRPC server sends ahead of a reply body, HPACK encoded.
std::string response_head_block() {
    tinyrpc::http2::internal::HpackEncoder encoder;
    return encoder.encode({{":status", "200"}, {"content-type", "application/grpc"}});
}

// A server small enough to script: one accepted connection, the preface exchange, then the
// frames it was given -- written once the client has acknowledged our SETTINGS, so the call
// reads them rather than the connection setup -- and finally a read loop that keeps the
// client's acknowledgements and credit from backing up until the client hangs up.
class ScriptedServer {
public:
    explicit ScriptedServer(std::vector<std::string> frames,
                            std::vector<std::string> later_frames = {},
                            std::uint32_t later_stream_id = 3,
                            std::vector<tinyrpc::http2::Setting> settings = {})
        : frames_(std::move(frames)),
          later_frames_(std::move(later_frames)),
          later_stream_id_(later_stream_id),
          settings_(std::move(settings)) {
        auto listener = tinyrpc::create_tcp_listener("127.0.0.1", 0);
        if (!listener.has_value()) {
            return;
        }
        listener_ = std::move(listener.value());
        const auto port = tinyrpc::bound_port(listener_.get());
        if (!port.has_value()) {
            return;
        }
        port_ = port.value();
        thread_ = std::thread([this] { serve(); });
    }

    ~ScriptedServer() {
        stopping_ = true;
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    ScriptedServer(const ScriptedServer&) = delete;
    ScriptedServer& operator=(const ScriptedServer&) = delete;

    std::uint16_t port() const noexcept { return port_; }

    // Diagnosis: the frame types this end has read, in order.
    std::string frame_types() const {
        std::string types;
        const std::size_t header_size = tinyrpc::http2::internal::FRAME_HEADER_SIZE;
        const BufferView view(from_client_);
        std::size_t offset = tinyrpc::http2::internal::CLIENT_PREFACE.size();
        while (offset + header_size <= view.size()) {
            const auto header = tinyrpc::http2::internal::parse_frame_header(view.drop(offset));
            if (!header.has_value()) {
                types.append("!");
                return types;
            }
            types.push_back(static_cast<char>('0' + static_cast<int>(header.value().type)));
            types.push_back(
                static_cast<char>('a' + static_cast<int>(header.value().stream_id % 26)));
            const std::size_t total = header_size + header.value().length;
            if (offset + total > view.size()) {
                types.append("?");
                return types;
            }
            offset += total;
        }
        return types;
    }

    // Diagnosis: what this end has read, and whether it got past the client's SETTINGS ack.
    std::size_t received_bytes() const noexcept { return received_bytes_.load(); }
    bool acked() const noexcept { return acked_.load(); }

    // What the client said about a stream it is finished with, in the form it said it.
    struct Reset {
        std::uint32_t stream_id = 0;
        std::uint32_t error = 0;
    };

    // Waits for the reset the client writes on `stream_id`, or reports that none came. The
    // client's bytes are read on the serving thread, so this is the only place a test can see
    // what it wrote.
    std::optional<Reset> wait_for_reset(std::uint32_t stream_id, int timeout_ms) {
        std::unique_lock<std::mutex> lock(reset_mutex_);
        reset_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                           [&] { return reset_.has_value() && reset_->stream_id == stream_id; });
        if (!reset_.has_value() || reset_->stream_id != stream_id) {
            return std::nullopt;
        }
        return reset_;
    }

    // What the client handed back to the connection's window, as the frames it wrote show it.
    std::size_t connection_credit() {
        std::lock_guard<std::mutex> lock(body_mutex_);
        return connection_credit_;
    }

    // How the client wrote one stream's body, in the form it wrote it.
    struct Body {
        int frames = 0;
        std::size_t bytes = 0;
        // A DATA frame ended the body.
        bool ended = false;
        // Trailers ended it instead, as the second header block on the stream.
        bool trailers = false;
        std::string trailer_block;
    };

    // Waits until the body of `stream_id` has been ended, one way or the other.
    std::optional<Body> wait_for_body(std::uint32_t stream_id, int timeout_ms) {
        std::unique_lock<std::mutex> lock(body_mutex_);
        body_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] {
            const auto found = bodies_.find(stream_id);
            return found != bodies_.end() && (found->second.ended || found->second.trailers);
        });
        const auto found = bodies_.find(stream_id);
        if (found == bodies_.end() || (!found->second.ended && !found->second.trailers)) {
            return std::nullopt;
        }
        return found->second;
    }

private:
    static bool wait_ready(tinyrpc::NativeSocket fd, bool write, int timeout_ms) {
        tinyrpc::test::PollFd pending{};
        pending.fd = fd;
        pending.events = static_cast<short>(write ? POLLOUT : POLLIN);
        return tinyrpc::test::poll(&pending, 1, timeout_ms) > 0;
    }

    static bool write_all(tinyrpc::NativeSocket fd, std::string_view bytes) {
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const ssize_t sent = tinyrpc::test::send_bytes(
                fd, bytes.data() + offset, bytes.size() - offset, tinyrpc::SEND_NO_SIGNAL_FLAGS);
            if (sent > 0) {
                offset += static_cast<std::size_t>(sent);
                continue;
            }
            if (sent < 0 && errno == EINTR) {
                continue;
            }
            if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
                wait_ready(fd, true, 2000)) {
                continue;
            }
            return false;
        }
        return true;
    }

    enum class ReadOutcome {
        // The client wrote something, and it is in the buffer.
        Bytes,
        // Nothing arrived in time. Not the end of anything: a test may be waiting on a write the
        // client has not made yet.
        Quiet,
        // The client hung up, or the read failed.
        Closed,
    };

    ReadOutcome read_chunk(tinyrpc::NativeSocket fd, int timeout_ms, std::string& into) {
        if (!wait_ready(fd, false, timeout_ms)) {
            return ReadOutcome::Quiet;
        }
        std::uint8_t chunk[4096];
        const std::ptrdiff_t received = tinyrpc::test::recv_bytes(fd, chunk, sizeof(chunk));
        if (received <= 0) {
            return ReadOutcome::Closed;
        }
        into.append(reinterpret_cast<const char*>(chunk), static_cast<std::size_t>(received));
        received_bytes_ += static_cast<std::size_t>(received);
        // Scanned here rather than by each caller: what a caller is looking for may arrive in the
        // same segment as the bytes some earlier read of this connection was after.
        note_frames();
        return ReadOutcome::Bytes;
    }

    // Records what the client wrote about a stream: the reset it sent when one is finished with,
    // how it split a body, and whether the body ended in DATA or in a second header block. Every
    // read walks the whole buffer from the preface and builds the answer afresh -- counting as it
    // goes would count the same frame again on the next read -- and a frame the buffer only holds
    // in part waits for the bytes that complete it.
    void note_frames() {
        const std::size_t header_size = tinyrpc::http2::internal::FRAME_HEADER_SIZE;
        const BufferView view(from_client_);
        std::unordered_map<std::uint32_t, Body> bodies;
        std::optional<Reset> reset;
        std::size_t credit = 0;
        std::size_t offset = tinyrpc::http2::internal::CLIENT_PREFACE.size();
        while (offset + header_size <= view.size()) {
            const auto header = tinyrpc::http2::internal::parse_frame_header(view.drop(offset));
            if (!header.has_value()) {
                break;
            }
            const std::size_t total = header_size + header.value().length;
            if (offset + total > view.size()) {
                break;
            }
            if (header.value().type == FrameType::RstStream) {
                const auto error = tinyrpc::http2::internal::parse_rst_stream(
                    view.subview(offset + header_size, header.value().length));
                if (error.has_value()) {
                    reset =
                        Reset{header.value().stream_id, static_cast<std::uint32_t>(error.value())};
                }
            }
            if (header.value().type == FrameType::Data) {
                Body& body = bodies[header.value().stream_id];
                body.frames += 1;
                body.bytes += header.value().length;
                body.ended = body.ended ||
                             tinyrpc::http2::internal::has_flag(header.value(), FLAG_END_STREAM);
            }
            if (header.value().type == FrameType::Headers &&
                tinyrpc::http2::internal::has_flag(header.value(), FLAG_END_STREAM)) {
                // A head that ends the stream is trailers: the request head itself never does.
                Body& body = bodies[header.value().stream_id];
                body.trailers = true;
                body.trailer_block = std::string(
                    view.subview(offset + header_size, header.value().length).as_string_view());
            }
            if (header.value().type == FrameType::WindowUpdate && header.value().stream_id == 0) {
                const auto increment = tinyrpc::http2::internal::parse_window_update(
                    view.subview(offset + header_size, header.value().length));
                if (increment.has_value()) {
                    credit += increment.value();
                }
            }
            offset += total;
        }
        // Bodies and credit first, then the reset: a test that waited for one of them is about to
        // read the others, and what they all describe came out of the same walk.
        {
            std::lock_guard<std::mutex> lock(body_mutex_);
            bodies_ = std::move(bodies);
            connection_credit_ = credit;
            body_cv_.notify_all();
        }
        std::lock_guard<std::mutex> lock(reset_mutex_);
        if (reset.has_value() && !reset_.has_value()) {
            reset_ = reset;
        }
        reset_cv_.notify_all();
    }

    // Whether the client has opened the given stream, read off the same buffer.
    bool seen_headers(std::uint32_t stream_id) const {
        const std::size_t header_size = tinyrpc::http2::internal::FRAME_HEADER_SIZE;
        const BufferView view(from_client_);
        std::size_t offset = tinyrpc::http2::internal::CLIENT_PREFACE.size();
        while (offset + header_size <= view.size()) {
            const auto header = tinyrpc::http2::internal::parse_frame_header(view.drop(offset));
            if (!header.has_value()) {
                return false;
            }
            const std::size_t total = header_size + header.value().length;
            if (offset + total > view.size()) {
                return false;
            }
            if (header.value().type == FrameType::Headers &&
                header.value().stream_id == stream_id) {
                return true;
            }
            offset += total;
        }
        return false;
    }

    // Reads past the client's preface until it has acknowledged our SETTINGS, which it does only
    // once its connection setup has read ours. What it read stays in `from_client_`: a client fast
    // enough to put its first request in the same segment would otherwise lose it to this read,
    // and that request is what the test is about.
    bool wait_for_settings_ack(tinyrpc::NativeSocket fd) {
        const std::size_t preface = tinyrpc::http2::internal::CLIENT_PREFACE.size();
        const std::size_t header_size = tinyrpc::http2::internal::FRAME_HEADER_SIZE;
        for (;;) {
            const BufferView view(from_client_);
            std::size_t offset = preface;
            while (offset + header_size <= view.size()) {
                const auto header = tinyrpc::http2::internal::parse_frame_header(view.drop(offset));
                if (!header.has_value()) {
                    return false;
                }
                const std::size_t total = header_size + header.value().length;
                if (offset + total > view.size()) {
                    break;
                }
                if (header.value().type == FrameType::Settings &&
                    tinyrpc::http2::internal::has_flag(header.value(), FLAG_ACK)) {
                    acked_ = true;
                    return true;
                }
                offset += total;
            }
            if (read_chunk(fd, 2000, from_client_) == ReadOutcome::Closed) {
                return false;
            }
        }
    }

    // Reads until the client opens the given stream, which is the moment its request exists and
    // a reply can be answered to it.
    bool wait_for_headers(tinyrpc::NativeSocket fd, std::uint32_t stream_id) {
        while (!seen_headers(stream_id)) {
            if (read_chunk(fd, 2000, from_client_) == ReadOutcome::Closed) {
                return false;
            }
        }
        return true;
    }

    // Whether the client has written any request head at all: the first moment a scripted frame
    // about a stream has one to be the answer to.
    bool seen_request_head() const {
        const std::size_t header_size = tinyrpc::http2::internal::FRAME_HEADER_SIZE;
        const BufferView view(from_client_);
        std::size_t offset = tinyrpc::http2::internal::CLIENT_PREFACE.size();
        while (offset + header_size <= view.size()) {
            const auto header = tinyrpc::http2::internal::parse_frame_header(view.drop(offset));
            if (!header.has_value()) {
                return false;
            }
            const std::size_t total = header_size + header.value().length;
            if (offset + total > view.size()) {
                return false;
            }
            if (header.value().type == FrameType::Headers && header.value().stream_id != 0) {
                return true;
            }
            offset += total;
        }
        return false;
    }

    // Whether the first phase of the script carries a frame about a stream. Those are answers, and
    // an answer cannot precede the request it answers: this client reads the wire as it arrives
    // rather than when a call gets round to it, so a frame about a stream it has not opened would
    // be refused as a protocol error before the case it is written for is reached.
    bool script_answers_a_stream() const {
        const std::size_t header_size = tinyrpc::http2::internal::FRAME_HEADER_SIZE;
        for (const std::string& frame : frames_) {
            if (frame.size() < header_size) {
                continue;
            }
            const BufferView view(frame);
            const auto header = tinyrpc::http2::internal::parse_frame_header(view);
            if (!header.has_value()) {
                continue;
            }
            if (header.value().stream_id != 0) {
                return true;
            }
        }
        return false;
    }

    bool wait_for_request_head(tinyrpc::NativeSocket fd) {
        while (!seen_request_head()) {
            if (read_chunk(fd, 2000, from_client_) == ReadOutcome::Closed) {
                return false;
            }
        }
        return true;
    }

    void serve() {
        // The listener is non blocking like every socket in this tree, so a connection
        // that has not arrived yet is waited for rather than reported as a failure.
        if (!wait_ready(listener_.get(), false, 2000)) {
            return;
        }
        auto peer = tinyrpc::accept_connection(listener_.get());
        if (!peer.has_value()) {
            return;
        }
        const tinyrpc::NativeSocket fd = peer->get();
        if (!write_all(fd, tinyrpc::http2::internal::make_settings_frame(settings_, 0)) ||
            !wait_for_settings_ack(fd)) {
            return;
        }
        if (script_answers_a_stream() && !wait_for_request_head(fd)) {
            return;
        }
        for (const std::string& frame : frames_) {
            if (!write_all(fd, frame)) {
                return;
            }
        }
        // A second phase waits for the stream it answers: a reply written before its request
        // would be read by the call that is already running.
        if (!later_frames_.empty()) {
            if (!wait_for_headers(fd, later_stream_id_)) {
                return;
            }
            for (const std::string& frame : later_frames_) {
                if (!write_all(fd, frame)) {
                    return;
                }
            }
        }
        // Reads until the test is done with this connection, not until a quiet interval: what the
        // client writes is what a test may be waiting for, so no read here decides that the
        // connection has nothing left to say.
        while (!stopping_) {
            if (read_chunk(fd, 50, from_client_) == ReadOutcome::Closed) {
                return;
            }
        }
    }

    tinyrpc::FdGuard listener_;
    std::vector<std::string> frames_;
    // The frames of the second phase, written once `later_stream_id_` has been opened.
    std::vector<std::string> later_frames_;
    std::uint32_t later_stream_id_ = 3;
    // Everything the client wrote to this connection, kept because the reset a test waits for
    // can arrive in the same chunk as the frames of the request around it.
    std::string from_client_;
    std::atomic<std::size_t> received_bytes_{0};
    std::atomic<bool> acked_{false};
    std::mutex reset_mutex_;
    std::condition_variable reset_cv_;
    std::optional<Reset> reset_;
    std::mutex body_mutex_;
    std::condition_variable body_cv_;
    std::unordered_map<std::uint32_t, Body> bodies_;
    std::size_t connection_credit_ = 0;
    // What this peer says it accepts, sent as its connection SETTINGS.
    std::vector<tinyrpc::http2::Setting> settings_;
    std::thread thread_;
    std::atomic<bool> stopping_{false};
    std::uint16_t port_ = 0;
};

class ClientTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        server_ = std::make_unique<Http2Server>(reactor_);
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
        server_->route("/echo/Rich", [](const GrpcRequest&) {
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

TEST_F(ClientTest, AnswersAUnaryCall) {
    Client client;
    const Expected<void> connected = client.connect("127.0.0.1", port());
    ASSERT_TRUE(connected.has_value()) << tinyrpc::to_string(connected.error());
    ASSERT_TRUE(client.connected());
    EXPECT_TRUE(client.negotiated_protocol().empty()) << "h2c negotiates nothing";

    const auto result = client.unary("/echo/Echo", BufferView(std::string_view("ping")));
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(result.value().status, GrpcStatus::Ok);
    EXPECT_EQ(result.value().message, "echo:ping");
    EXPECT_EQ(server_->request_count(), 1U);
}

TEST_F(ClientTest, ReportsTheStatusOfARefusedCall) {
    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());
    const auto result = client.unary("/echo/Fails", BufferView(std::string_view("x")));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result.value().status, GrpcStatus::PermissionDenied);
    EXPECT_EQ(result.value().status_message, "not allowed");
    EXPECT_TRUE(result.value().message.empty());
}

// The rich status the server put in `grpc-status-details-bin` arrives as a `google.rpc.Status`
// the caller can read: base64 decoded, protobuf parsed, the code and message the trailers state
// repeated inside it, and the opaque details kept as the sender wrote them.
TEST_F(ClientTest, ExposesTheRichStatusTheServerSent) {
    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());
    const auto result = client.unary("/echo/Rich", BufferView(std::string_view("x")));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result.value().status, GrpcStatus::PermissionDenied);
    EXPECT_EQ(result.value().status_message, "not allowed");
    // `status_details` is a std::optional, and clang-tidy's optional check follows control flow
    // rather than the gtest assertion, so the absence branch is spelled out.
    const auto details = result.value().status_details;
    if (!details.has_value()) {
        FAIL() << "the reply carried no google.rpc.Status";
        return;
    }
    EXPECT_EQ(details.value().code, GrpcStatus::PermissionDenied);
    EXPECT_EQ(details.value().message, "not allowed");
    ASSERT_EQ(details.value().details.size(), 1U);
    EXPECT_EQ(details.value().details[0].type_url, "type.googleapis.com/tinyrpc.Debug");
    EXPECT_EQ(details.value().details[0].value, "why");

    // The raw trailer is still handed over, so a caller that has its own protobuf runtime reads
    // the same bytes this layer did.
    bool raw = false;
    for (const auto& trailer : result.value().trailers) {
        raw = raw || trailer.first == "grpc-status-details-bin";
    }
    EXPECT_TRUE(raw);
}

TEST_F(ClientTest, ReportsAnUnknownMethodAsUnimplemented) {
    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());
    const auto result = client.unary("/echo/Missing", BufferView(std::string_view("x")));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result.value().status, GrpcStatus::Unimplemented);
}

// The server percent-encodes `grpc-message` on the wire and the client decodes it again, so
// a caller reads the text the handler wrote.
TEST_F(ClientTest, DecodesTheStatusMessageTheServerPercentEncodes) {
    server_->route("/echo/Encoded", [](const GrpcRequest&) {
        GrpcReply reply;
        reply.status = GrpcStatus::InvalidArgument;
        reply.status_message = std::string("two\nlines 100% \xC3\xA9");
        return reply;
    });
    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());
    const auto result = client.unary("/echo/Encoded", BufferView(std::string_view("x")));
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(result.value().status, GrpcStatus::InvalidArgument);
    EXPECT_EQ(result.value().status_message, std::string("two\nlines 100% \xC3\xA9"));
}

// Larger than the 64 KiB a stream starts with, in both directions: the request has to wait for
// the server to grant window, and the reply has to be acknowledged as it is consumed.
TEST_F(ClientTest, CarriesAMessageLargerThanTheInitialWindow) {
    const std::string payload(300U * 1024U, 'q');
    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());
    const auto result = client.unary("/echo/Echo", BufferView(payload));
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(result.value().message, "echo:" + payload);
}

TEST_F(ClientTest, UsesOneConnectionForSequentialCalls) {
    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());
    for (int index = 0; index < 3; ++index) {
        const auto result = client.unary("/echo/Echo", BufferView(std::string_view("again")));
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(result.value().message, "echo:again");
    }
    EXPECT_EQ(server_->request_count(), 3U);
    EXPECT_EQ(server_->connection_count(), 1U) << "the connection is reused, not re-dialled";
}

TEST_F(ClientTest, RefusesAnOversizedMessageBeforeSendingIt) {
    ClientOptions options;
    options.max_message_size = 16;
    Client client(options);
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());
    const std::string payload(64, 'q');
    const auto result = client.unary("/echo/Echo", BufferView(payload));
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), tinyrpc::ErrorCode::LIMIT_EXCEEDED);
    EXPECT_EQ(server_->request_count(), 0U) << "nothing may reach the handler";
}

// ---------------------------------------------------------------------------
// The bridge: gRPC reaching a service table that the native protocol also answers from.
// ---------------------------------------------------------------------------

TEST(GrpcBridgeTest, ReachesTheHandlerTheNativeProtocolRegistered) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer rpc(reactor);
    ASSERT_TRUE(rpc.register_service("echo.Echo",
                                     [](std::string_view method, BufferView request) {
                                         tinyrpc::Buffer reply;
                                         std::string text = "native:";
                                         text += method;
                                         text += ':';
                                         text.append(request.as_string_view());
                                         reply.append(text);
                                         return tinyrpc::Expected<tinyrpc::Buffer>(
                                             std::move(reply));
                                     })
                    .has_value());
    Http2Server endpoint(reactor);
    tinyrpc::rpc::GrpcBridge bridge(rpc);
    bridge.attach(endpoint);
    ASSERT_TRUE(endpoint.start("127.0.0.1", 0).has_value());
    tinyrpc::test::ReactorLoop loop(reactor);

    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", endpoint.port()).has_value());
    const auto result = client.unary("/echo.Echo/Once", BufferView(std::string_view("hi")));
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(result.value().status, GrpcStatus::Ok);
    EXPECT_EQ(result.value().message, "native:Once:hi");
}

// A service whose handler answers from a worker thread cannot be waited for by a reactor
// caller, so the bridge declines instead of hanging the stream.
TEST(GrpcBridgeTest, DeclinesAServiceItCannotServeSynchronously) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer::Options options;
    options.worker_count = 1;
    RpcServer rpc(reactor, options);
    ASSERT_TRUE(rpc.register_async_service(
                       "slow.Service",
                       [](RpcServer::RequestContext context, tinyrpc::Buffer request) {
                           context.reply(tinyrpc::Expected<tinyrpc::Buffer>(std::move(request)));
                       })
                    .has_value());
    Http2Server endpoint(reactor);
    tinyrpc::rpc::GrpcBridge bridge(rpc);
    bridge.attach(endpoint);
    ASSERT_TRUE(endpoint.start("127.0.0.1", 0).has_value());
    tinyrpc::test::ReactorLoop loop(reactor);

    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", endpoint.port()).has_value());
    const auto result = client.unary("/slow.Service/Work", BufferView(std::string_view("x")));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result.value().status, GrpcStatus::Unimplemented);
}

TEST(GrpcBridgeTest, CarriesTheBearerTokenIntoTheInterceptorChain) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer::Options options;
    tinyrpc::rpc::AuthOptions auth;
    auth.credentials.push_back(tinyrpc::rpc::Credential{"s3cret", "grader"});
    options.interceptors.add(tinyrpc::rpc::make_auth_interceptor(auth));
    RpcServer rpc(reactor, options);
    ASSERT_TRUE(rpc.register_service("secure.Service",
                                     [](std::string_view, BufferView request) {
                                         tinyrpc::Buffer reply;
                                         reply.append(request);
                                         return tinyrpc::Expected<tinyrpc::Buffer>(
                                             std::move(reply));
                                     })
                    .has_value());
    Http2Server endpoint(reactor);
    tinyrpc::rpc::GrpcBridge bridge(rpc);
    bridge.attach(endpoint);
    ASSERT_TRUE(endpoint.start("127.0.0.1", 0).has_value());
    tinyrpc::test::ReactorLoop loop(reactor);

    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", endpoint.port()).has_value());
    const auto denied = client.unary("/secure.Service/Call", BufferView(std::string_view("x")));
    ASSERT_TRUE(denied.has_value());
    EXPECT_EQ(denied.value().status, GrpcStatus::Unauthenticated);

    // The same call with the token the chain knows: the bridge reads `authorization: Bearer`
    // and hands it to the interceptor as the metadata field it was written for.
    tinyrpc::http2::GrpcRequest request;
    request.path = "/secure.Service/Call";
    request.message = "x";
    request.metadata.push_back(tinyrpc::http2::HeaderField{"authorization", "Bearer s3cret"});
    const tinyrpc::http2::GrpcReply reply = bridge.call(request);
    EXPECT_EQ(reply.status, GrpcStatus::Ok);
    EXPECT_EQ(reply.message, "x");
}

// From here down: the frames a gRPC server may legally send that the server in this tree
// does not, read by the client through a scripted peer.

TEST(Http2ClientWireTest, ReassemblesAResponseHeaderBlockSplitAcrossContinuationFrames) {
    const std::string block = response_head_block();
    const std::size_t third = block.size() / 3U;
    std::vector<std::string> frames;
    frames.push_back(
        frame_bytes(FrameType::Headers, 0, 1, std::string_view(block).substr(0, third)));
    frames.push_back(
        frame_bytes(FrameType::Continuation, 0, 1, std::string_view(block).substr(third, third)));
    frames.push_back(frame_bytes(FrameType::Continuation, FLAG_END_HEADERS, 1,
                                 std::string_view(block).substr(2U * third)));
    frames.push_back(frame_bytes(
        FrameType::Data, FLAG_END_STREAM, 1,
        tinyrpc::http2::encode_grpc_message(BufferView(std::string_view("reassembled")))));
    ScriptedServer server(std::move(frames));
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(h2_connected.has_value()) << tinyrpc::to_string(h2_connected.error());
    const auto result = client.unary("/echo/Echo", BufferView(std::string_view("x")));
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(result.value().status, GrpcStatus::Ok);
    EXPECT_EQ(result.value().message, "reassembled");
}

// RFC 9113 section 6.2: a CONTINUATION frame belongs to the stream that opened the block.
TEST(Http2ClientWireTest, RefusesAContinuationThatBelongsToAnotherStream) {
    const std::string block = response_head_block();
    const std::size_t half = block.size() / 2U;
    std::vector<std::string> frames;
    frames.push_back(
        frame_bytes(FrameType::Headers, 0, 1, std::string_view(block).substr(0, half)));
    frames.push_back(frame_bytes(FrameType::Continuation, FLAG_END_HEADERS, 3,
                                 std::string_view(block).substr(half)));
    ScriptedServer server(std::move(frames));
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(h2_connected.has_value()) << tinyrpc::to_string(h2_connected.error());
    const auto result = client.unary("/echo/Echo", BufferView(std::string_view("x")));
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), tinyrpc::ErrorCode::HTTP2_PROTOCOL_ERROR);
}

// RFC 9113 section 6.2: nothing but CONTINUATION may arrive inside an open header block.
TEST(Http2ClientWireTest, RefusesAFrameInsideAnOpenHeaderBlock) {
    std::vector<std::string> frames;
    frames.push_back(frame_bytes(FrameType::Headers, 0, 1, response_head_block()));
    frames.push_back(
        frame_bytes(FrameType::Data, FLAG_END_STREAM, 1,
                    tinyrpc::http2::encode_grpc_message(BufferView(std::string_view("early")))));
    ScriptedServer server(std::move(frames));
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(h2_connected.has_value()) << tinyrpc::to_string(h2_connected.error());
    const auto result = client.unary("/echo/Echo", BufferView(std::string_view("x")));
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), tinyrpc::ErrorCode::HTTP2_PROTOCOL_ERROR);
}

// The per block bound the server holds a request to is kept on a reply as well.
TEST(Http2ClientWireTest, RefusesAResponseHeaderBlockSplitIntoTooManyFragments) {
    std::vector<std::string> frames;
    frames.push_back(frame_bytes(FrameType::Headers, 0, 1, response_head_block()));
    for (std::size_t count = 1U; count < tinyrpc::HTTP2_MAX_CONTINUATION_COUNT; ++count) {
        frames.push_back(frame_bytes(FrameType::Continuation, 0, 1, ""));
    }
    // The fragment past the bound ends the block; it is the one that is refused.
    frames.push_back(frame_bytes(FrameType::Continuation, FLAG_END_HEADERS, 1, ""));
    ScriptedServer server(std::move(frames));
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(h2_connected.has_value()) << tinyrpc::to_string(h2_connected.error());
    const auto result = client.unary("/echo/Echo", BufferView(std::string_view("x")));
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), tinyrpc::ErrorCode::HTTP2_PROTOCOL_ERROR);
}

// A Trailers-Only reply whose message was percent-encoded, including an escape that is not
// one and a percent sign with nothing after it.
TEST(Http2ClientWireTest, DecodesAPercentEncodedStatusMessage) {
    tinyrpc::http2::internal::HpackEncoder encoder;
    const std::string block = encoder.encode({{":status", "200"},
                                              {"content-type", "application/grpc"},
                                              {"grpc-status", "3"},
                                              {"grpc-message", "bad%0Aline%01 %25 %G1"}});
    std::vector<std::string> frames;
    frames.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS | FLAG_END_STREAM, 1, block));
    ScriptedServer server(std::move(frames));
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(h2_connected.has_value()) << tinyrpc::to_string(h2_connected.error());
    const auto result = client.unary("/echo/Echo", BufferView(std::string_view("x")));
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(result.value().status, GrpcStatus::InvalidArgument);
    EXPECT_EQ(result.value().status_message, std::string("bad\nline\x01 % %G1"));
}

// RFC 9113 section 6.1: a DATA frame may be padded, and the padding is not message bytes.
TEST(Http2ClientWireTest, StripsPaddingFromAReplyBody) {
    std::string payload;
    payload.push_back(static_cast<char>(4));
    payload += tinyrpc::http2::encode_grpc_message(BufferView(std::string_view("padded")));
    payload.append(4U, '\0');
    std::vector<std::string> frames;
    frames.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS, 1, response_head_block()));
    frames.push_back(frame_bytes(FrameType::Data, FLAG_PADDED | FLAG_END_STREAM, 1, payload));
    ScriptedServer server(std::move(frames));
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(h2_connected.has_value()) << tinyrpc::to_string(h2_connected.error());
    const auto result = client.unary("/echo/Echo", BufferView(std::string_view("x")));
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(result.value().status, GrpcStatus::Ok);
    EXPECT_EQ(result.value().message, "padded");
}

// A padding length longer than its frame is a malformed frame, as it is on the server.
TEST(Http2ClientWireTest, RefusesAPaddingLengthLongerThanItsFrame) {
    std::string payload;
    payload.push_back(static_cast<char>(9));
    payload += tinyrpc::http2::encode_grpc_message(BufferView(std::string_view("x")));
    std::vector<std::string> frames;
    frames.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS, 1, response_head_block()));
    frames.push_back(frame_bytes(FrameType::Data, FLAG_PADDED | FLAG_END_STREAM, 1, payload));
    ScriptedServer server(std::move(frames));
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    if (!h2_connected.has_value()) {
        // The client reads on its own loop now, so the peer's bad frame can land before
        // connect() returns and the refusal is reported here instead of on the call below.
        EXPECT_EQ(h2_connected.error(), tinyrpc::ErrorCode::HTTP2_MALFORMED_FRAME);
        return;
    }
    const auto result = client.unary("/echo/Echo", BufferView(std::string_view("x")));
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), tinyrpc::ErrorCode::HTTP2_MALFORMED_FRAME);
}

// A window may not grow past 2^31-1; the connection starts at 65535, so the largest legal
// increment is the one that would push it over.
TEST(Http2ClientWireTest, RefusesAWindowUpdateThatWouldOverflowTheSendWindow) {
    std::vector<std::string> frames;
    frames.push_back(tinyrpc::http2::internal::make_window_update(0, 0x7FFFFFFFU));
    ScriptedServer server(std::move(frames));
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    if (!h2_connected.has_value()) {
        // The client reads on its own loop now, so the peer's bad frame can land before
        // connect() returns and the refusal is reported here instead of on the call below.
        EXPECT_EQ(h2_connected.error(), tinyrpc::ErrorCode::HTTP2_STREAM_ERROR);
        return;
    }
    const auto result = client.unary("/echo/Echo", BufferView(std::string_view("x")));
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), tinyrpc::ErrorCode::HTTP2_STREAM_ERROR);
}

// RFC 9113 section 6.1: DATA on the connection itself is a protocol error, and this client
// never opens a stream other than the one carrying the call.
TEST(Http2ClientWireTest, RefusesDataOnAStreamTheClientDidNotOpen) {
    std::vector<std::string> frames;
    frames.push_back(
        frame_bytes(FrameType::Data, FLAG_END_STREAM, 0,
                    tinyrpc::http2::encode_grpc_message(BufferView(std::string_view("stray")))));
    ScriptedServer server(std::move(frames));
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    if (!h2_connected.has_value()) {
        // The client reads on its own loop now, so the peer's bad frame can land before
        // connect() returns and the refusal is reported here instead of on the call below.
        EXPECT_EQ(h2_connected.error(), tinyrpc::ErrorCode::HTTP2_PROTOCOL_ERROR);
        return;
    }
    const auto result = client.unary("/echo/Echo", BufferView(std::string_view("x")));
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), tinyrpc::ErrorCode::HTTP2_PROTOCOL_ERROR);
}
// The header the peer reads before the body: the budget this call is prepared to spend, written
// in a unit a server parses without rounding. A budget under a second keeps its milliseconds,
// because rounding 1500 up to 2S would hand the peer a deadline the caller did not offer.
TEST(GrpcTimeoutFormatTest, WritesTheUnitTheBudgetIsSpentIn) {
    using tinyrpc::http2::internal::format_grpc_timeout;
    EXPECT_EQ(format_grpc_timeout(3000U), "3S");
    EXPECT_EQ(format_grpc_timeout(1500U), "1500m");
    EXPECT_EQ(format_grpc_timeout(1U), "1m");
    // Zero at this layer is "whatever the connection was configured with" further up, and the
    // honest answer here is the soonest deadline a peer can act on rather than an absent header.
    EXPECT_EQ(format_grpc_timeout(0U), "1m");
}

// The reply side of the same negotiation: a client that advertised zstd reads a zstd body, and
// the bytes it hands back are the message rather than the compressed form of it.
TEST(Http2ClientCompressionTest, ReadsAReplyItAdvertised) {
    const std::shared_ptr<const tinyrpc::codec::Compressor> compressor =
        tinyrpc::compress::make_compressor("zstd", 1);
    ASSERT_NE(compressor, nullptr) << "this build carries no zstd compressor";

    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    tinyrpc::http2::Http2Server::Options options;
    options.grpc_compression.encoding = "zstd";
    options.grpc_compression.compressor = compressor;
    Http2Server server(reactor, options);
    server.route("/echo/Echo", [](const GrpcRequest& request) {
        GrpcReply reply;
        reply.message = "echo:" + request.message;
        return reply;
    });
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    ClientOptions client_options;
    client_options.accept_encodings = tinyrpc::http2::grpc_accept_encodings();
    ASSERT_FALSE(client_options.accept_encodings.empty()) << "this build advertises no coding";
    Client client(client_options);
    const Expected<void> connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(connected.has_value()) << tinyrpc::to_string(connected.error());

    // Long enough that the server's own estimator decides compressing is worth it; a handful of
    // bytes would be answered as they are and this case would prove nothing.
    const std::string body(4096, 'a');
    const auto result = client.unary("/echo/Echo", BufferView(std::string_view(body)));
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(result.value().status, GrpcStatus::Ok);
    EXPECT_EQ(result.value().message, "echo:" + body);

    reactor.stop();
    if (loop.joinable()) {
        loop.join();
    }
    server.stop();
}

// The request side, with nothing to compress: gRPC allows a request whose message is zero bytes,
// every compressor here refuses an empty input, and a client that compressed anyway would fail the
// call before a byte reached the wire. grpc-go's own empty request is what caught it -- the facade
// leg sends one -- so the rule is spelled out here as a case of its own rather than left to an
// interop run to notice.
TEST_F(ClientTest, SendsAnEmptyMessageWithoutCompressingIt) {
    ClientOptions options;
    options.request_encoding = "gzip";
    options.request_compressor = tinyrpc::compress::make_compressor("gzip", 1);
    if (options.request_compressor == nullptr) {
        GTEST_SKIP() << "this build carries no gzip compressor";
        return;
    }
    Client client(options);
    const Expected<void> connected = client.connect("127.0.0.1", port());
    ASSERT_TRUE(connected.has_value()) << tinyrpc::to_string(connected.error());

    const auto result = client.unary("/echo/Echo", BufferView(std::string_view{}));
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(result.value().status, GrpcStatus::Ok);
    EXPECT_EQ(result.value().message, "echo:");
    EXPECT_EQ(server_->request_count(), 1U);
}

// The prefix's flag is 0 or 1 and nothing else. A peer that sets 2 is sending a malformed
// message, not a compressed one: looking for a decoder for it would be reading bytes this client
// never agreed to, so the call fails where the byte is judged instead of deeper in a decode.
TEST(Http2ClientWireTest, RefusesAReplyWhoseCompressionFlagIsNeitherValue) {
    std::string body;
    body.push_back('\x02');
    body.append("\x00\x00\x00\x03", 4);
    body.append("abc");
    std::vector<std::string> frames;
    frames.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS, 1, response_head_block()));
    frames.push_back(frame_bytes(FrameType::Data, FLAG_END_STREAM, 1, body));
    ScriptedServer server(std::move(frames));
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(h2_connected.has_value()) << tinyrpc::to_string(h2_connected.error());
    const auto result = client.unary("/echo/Echo", BufferView(std::string_view("x")));
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), tinyrpc::ErrorCode::GRPC_INVALID_MESSAGE);
}

// RFC 9113 section 5.1: a frame about a stream that is already closed is that stream's error, not
// the connection's. The client answers it and keeps the connection, because the next call -- and
// every stream after it -- needs the connection it is on.
TEST(Http2ClientWireTest, AnswersAFrameAboutAClosedStreamAndKeepsTheConnection) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    std::vector<std::string> frames;
    frames.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS, 1, response_head_block()));
    frames.push_back(
        frame_bytes(FrameType::Data, FLAG_END_STREAM, 1,
                    tinyrpc::http2::encode_grpc_message(BufferView(std::string_view("first")))));
    // Late data for the stream the first call has just finished with.
    frames.push_back(frame_bytes(FrameType::Data, 0, 1, std::string_view("late")));

    std::vector<std::string> later;
    later.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS, 3, response_head_block()));
    later.push_back(
        frame_bytes(FrameType::Data, FLAG_END_STREAM, 3,
                    tinyrpc::http2::encode_grpc_message(BufferView(std::string_view("second")))));

    ScriptedServer server(std::move(frames), std::move(later));
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(h2_connected.has_value()) << tinyrpc::to_string(h2_connected.error());

    const auto first = client.unary("/echo/Echo", BufferView(std::string_view("x")));
    ASSERT_TRUE(first.has_value()) << tinyrpc::to_string(first.error());
    EXPECT_EQ(first.value().message, "first");

    const auto second = client.unary("/echo/Echo", BufferView(std::string_view("x")));
    ASSERT_TRUE(second.has_value()) << tinyrpc::to_string(second.error());
    EXPECT_EQ(second.value().message, "second");

    const std::optional<ScriptedServer::Reset> reset = server.wait_for_reset(1, 2000);
    ASSERT_TRUE(reset.has_value()) << "the closed stream was never answered";
    EXPECT_EQ(reset->error,
              static_cast<std::uint32_t>(tinyrpc::http2::internal::FrameError::StreamClosed));
    // NOLINTEND(bugprone-unchecked-optional-access)
}

// RFC 9113 section 6.5.2: MAX_CONCURRENT_STREAMS is a ceiling the peer enforces by resetting the
// excess, so opening past it spends a round trip and a reset to learn what the peer already said.
TEST(Http2ClientWireTest, RefusesAStreamBeyondWhatThePeerWillCarry) {
    ScriptedServer server({}, {}, 3,
                          {{tinyrpc::http2::internal::SETTING_MAX_CONCURRENT_STREAMS, 1}});
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(h2_connected.has_value()) << tinyrpc::to_string(h2_connected.error());

    auto first = client.open_stream("/echo/Echo");
    ASSERT_TRUE(first.has_value()) << tinyrpc::to_string(first.error());
    const auto second = client.open_stream("/echo/Echo");
    ASSERT_FALSE(second.has_value());
    EXPECT_EQ(second.error(), tinyrpc::ErrorCode::RESOURCE_EXHAUSTED);

    // Cancelling releases the slot: the peer's ceiling counts streams, not ids.
    ASSERT_TRUE(first.value().cancel().has_value());
    const auto third = client.open_stream("/echo/Echo");
    EXPECT_TRUE(third.has_value()) << tinyrpc::to_string(third.error());
}

// Cancelling is a reset the peer reads, and the slot is back before the write is even attempted:
// the caller has said it does not want the answer.
TEST(Http2ClientWireTest, CancellingAStreamSendsResetCancel) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    ScriptedServer server({});
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(h2_connected.has_value()) << tinyrpc::to_string(h2_connected.error());

    auto opened = client.open_stream("/echo/Echo");
    ASSERT_TRUE(opened.has_value()) << tinyrpc::to_string(opened.error());
    const std::uint32_t stream_id = opened.value().id();
    const Expected<void> cancelled = opened.value().cancel();
    ASSERT_TRUE(cancelled.has_value()) << tinyrpc::to_string(cancelled.error());
    EXPECT_FALSE(static_cast<bool>(opened.value()));

    const std::optional<ScriptedServer::Reset> reset = server.wait_for_reset(stream_id, 2000);
    ASSERT_TRUE(reset.has_value()) << "the cancelled stream was never reset";
    EXPECT_EQ(reset->error,
              static_cast<std::uint32_t>(tinyrpc::http2::internal::FrameError::Cancel));
    // NOLINTEND(bugprone-unchecked-optional-access)
}

// A stream whose handle went away is one nobody will read: the slot comes back at once, and the
// peer is told on the next write, because a destructor is not a place to wait on a socket.
TEST(Http2ClientWireTest, AbandonsAStreamWhoseHandleWentAway) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    ScriptedServer server({}, {}, 3,
                          {{tinyrpc::http2::internal::SETTING_MAX_CONCURRENT_STREAMS, 1}});
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(h2_connected.has_value()) << tinyrpc::to_string(h2_connected.error());

    std::uint32_t abandoned = 0;
    {
        const auto opened = client.open_stream("/echo/Echo");
        ASSERT_TRUE(opened.has_value()) << tinyrpc::to_string(opened.error());
        abandoned = opened.value().id();
    }
    const auto again = client.open_stream("/echo/Echo");
    ASSERT_TRUE(again.has_value()) << tinyrpc::to_string(again.error());
    EXPECT_EQ(again.value().id(), abandoned + 2U);

    const std::optional<ScriptedServer::Reset> reset = server.wait_for_reset(abandoned, 2000);
    ASSERT_TRUE(reset.has_value())
        << "the abandoned stream was never reset (acked " << server.acked() << ", read "
        << server.received_bytes() << " bytes, frames " << server.frame_types() << ")";
    EXPECT_EQ(reset->error,
              static_cast<std::uint32_t>(tinyrpc::http2::internal::FrameError::Cancel));
    // NOLINTEND(bugprone-unchecked-optional-access)
}

// What a caller hands over goes out as it handed it over: the client cuts a body only where the
// peer's frame size or window forces a cut, not where it would be convenient.
TEST(Http2ClientWireTest, SendsABodyInPiecesAndEndsTheStream) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    ScriptedServer server({});
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(h2_connected.has_value()) << tinyrpc::to_string(h2_connected.error());

    auto opened = client.open_stream("/echo/Echo");
    ASSERT_TRUE(opened.has_value()) << tinyrpc::to_string(opened.error());
    const std::uint32_t stream_id = opened.value().id();
    const Expected<void> first = opened.value().send(BufferView(std::string_view("hello")));
    ASSERT_TRUE(first.has_value()) << tinyrpc::to_string(first.error());
    const Expected<void> second = opened.value().send(BufferView(std::string_view(" world")));
    ASSERT_TRUE(second.has_value()) << tinyrpc::to_string(second.error());
    const Expected<void> ended = opened.value().finish();
    ASSERT_TRUE(ended.has_value()) << tinyrpc::to_string(ended.error());

    const std::optional<ScriptedServer::Body> body = server.wait_for_body(stream_id, 2000);
    ASSERT_TRUE(body.has_value()) << "the body was never ended";
    // Two pieces as written, and the empty frame that says the body is over.
    EXPECT_EQ(body->frames, 3);
    EXPECT_EQ(body->bytes, 11U);
    EXPECT_TRUE(body->ended);
    EXPECT_FALSE(body->trailers);
    // NOLINTEND(bugprone-unchecked-optional-access)
}

// Trailers are the second header block on a stream, and the only place fields may follow a body.
// They end the stream, so no DATA frame has to.
TEST(Http2ClientWireTest, EndsABodyWithTrailersInASecondHeaderBlock) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    ScriptedServer server({});
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(h2_connected.has_value()) << tinyrpc::to_string(h2_connected.error());

    auto opened = client.open_stream("/echo/Echo");
    ASSERT_TRUE(opened.has_value()) << tinyrpc::to_string(opened.error());
    const std::uint32_t stream_id = opened.value().id();
    const Expected<void> sent = opened.value().send(BufferView(std::string_view("hello")));
    ASSERT_TRUE(sent.has_value()) << tinyrpc::to_string(sent.error());
    const Expected<void> ended = opened.value().finish({{"x-checksum", "abc"}});
    ASSERT_TRUE(ended.has_value()) << tinyrpc::to_string(ended.error());

    const std::optional<ScriptedServer::Body> body = server.wait_for_body(stream_id, 2000);
    ASSERT_TRUE(body.has_value()) << "the trailers never arrived";
    EXPECT_EQ(body->frames, 1);
    EXPECT_EQ(body->bytes, 5U);
    EXPECT_FALSE(body->trailer_block.empty());
    EXPECT_FALSE(body->ended);
    ASSERT_TRUE(body->trailers);
    tinyrpc::http2::internal::HpackDecoder decoder;
    const auto fields = decoder.decode(BufferView(std::string_view(body->trailer_block)));
    ASSERT_TRUE(fields.has_value()) << tinyrpc::to_string(fields.error());
    ASSERT_EQ(fields->size(), 1U);
    EXPECT_EQ(fields->front().name, std::string("x-checksum"));
    EXPECT_EQ(fields->front().value, std::string("abc"));
    // NOLINTEND(bugprone-unchecked-optional-access)
}

// A stream whose body has been ended takes no more bytes, and saying so does not cost the
// connection: nothing was written, so nothing has to be taken back.
TEST(Http2ClientWireTest, RefusesAWriteAfterTheBodyWasEnded) {
    ScriptedServer server({});
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(h2_connected.has_value()) << tinyrpc::to_string(h2_connected.error());

    auto opened = client.open_stream("/echo/Echo");
    ASSERT_TRUE(opened.has_value()) << tinyrpc::to_string(opened.error());
    const Expected<void> ended = opened.value().finish();
    ASSERT_TRUE(ended.has_value()) << tinyrpc::to_string(ended.error());

    const Expected<void> late = opened.value().send(BufferView(std::string_view("late")));
    ASSERT_FALSE(late.has_value());
    EXPECT_EQ(late.error(), tinyrpc::ErrorCode::INVALID_ARGUMENT);
    const Expected<void> twice = opened.value().finish();
    ASSERT_FALSE(twice.has_value());
    EXPECT_EQ(twice.error(), tinyrpc::ErrorCode::INVALID_ARGUMENT);

    const auto next = client.open_stream("/echo/Echo");
    ASSERT_TRUE(next.has_value()) << tinyrpc::to_string(next.error());
    EXPECT_EQ(next.value().id(), opened.value().id() + 2U);
}

// GOAWAY is not the connection dying: the streams the peer named are still answered, and reading
// them is the whole reason the connection outlives the frame.
TEST(Http2ClientWireTest, AnswersTheStreamsThePeerPromisedBeforeGoingAway) {
    tinyrpc::http2::internal::HpackEncoder encoder;
    std::vector<std::string> after;
    after.push_back(tinyrpc::http2::internal::make_goaway(
        1, tinyrpc::http2::internal::FrameError::NoError, ""));
    after.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS, 1, response_head_block()));
    after.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS | FLAG_END_STREAM, 1,
                                encoder.encode({{"grpc-status", "0"}})));
    ScriptedServer server({}, std::move(after), 1);
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(h2_connected.has_value()) << tinyrpc::to_string(h2_connected.error());

    const auto result = client.unary("/echo/Echo", BufferView(std::string_view("x")));
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(result.value().status, GrpcStatus::Ok);
}

// The streams above the line the peer drew are over: it has said it will not answer them, and a
// caller waiting for a frame that is not coming would only be waiting out its deadline.
TEST(Http2ClientWireTest, FailsTheStreamsAboveThePeerGoawayLine) {
    std::vector<std::string> after;
    after.push_back(tinyrpc::http2::internal::make_goaway(
        0, tinyrpc::http2::internal::FrameError::NoError, ""));
    ScriptedServer server({}, std::move(after), 1);
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(h2_connected.has_value()) << tinyrpc::to_string(h2_connected.error());

    const auto result = client.unary("/echo/Echo", BufferView(std::string_view("x")));
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(result.value().status, GrpcStatus::Unavailable);

    // A new stream is not this connection's to open, and saying so does not close it either: the
    // answers the peer promised are still worth reading.
    const auto next = client.unary("/echo/Echo", BufferView(std::string_view("x")));
    ASSERT_FALSE(next.has_value());
    EXPECT_EQ(next.error(), tinyrpc::ErrorCode::CONNECTION_CLOSED);
    EXPECT_TRUE(client.connected());
}

// A client that reconnects is talking to a peer that has said nothing about draining, and a
// latch kept from the last connection would refuse every stream the new one was opened for.
TEST(Http2ClientWireTest, ForgetsTheDrainStateWhenItReconnects) {
    std::vector<std::string> drained_frames;
    drained_frames.push_back(tinyrpc::http2::internal::make_goaway(
        0, tinyrpc::http2::internal::FrameError::NoError, ""));
    ScriptedServer drained({}, std::move(drained_frames), 1);
    ASSERT_NE(drained.port(), 0U);
    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", drained.port()).has_value());
    const auto refused = client.unary("/echo/Echo", BufferView(std::string_view("x")));
    ASSERT_TRUE(refused.has_value()) << tinyrpc::to_string(refused.error());
    EXPECT_EQ(refused.value().status, GrpcStatus::Unavailable);

    tinyrpc::http2::internal::HpackEncoder encoder;
    std::vector<std::string> frames;
    frames.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS, 1, response_head_block()));
    frames.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS | FLAG_END_STREAM, 1,
                                 encoder.encode({{"grpc-status", "0"}})));
    ScriptedServer fresh(std::move(frames));
    ASSERT_NE(fresh.port(), 0U);
    ASSERT_TRUE(client.connect("127.0.0.1", fresh.port()).has_value());
    const auto answered = client.unary("/echo/Echo", BufferView(std::string_view("x")));
    ASSERT_TRUE(answered.has_value()) << tinyrpc::to_string(answered.error());
    EXPECT_EQ(answered.value().status, GrpcStatus::Ok);
}

// The table size a peer's header block names is a fact about one connection, so a client that
// reuses its decoder across a reconnect must forget it: the second peer announces the 4096 its
// own connection allows, which over a ceiling the first peer set to zero is an error.
TEST(Http2ClientWireTest, ForgetsTheHpackTableSizeAPeerChoseWhenItReconnects) {
    tinyrpc::http2::internal::HpackEncoder encoder;
    std::string lowered;
    tinyrpc::http2::internal::detail::append_integer(lowered, 0, 5, 0x20U);
    lowered += response_head_block();
    std::vector<std::string> frames;
    frames.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS, 1, lowered));
    frames.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS | FLAG_END_STREAM, 1,
                                 encoder.encode({{"grpc-status", "0"}})));
    ScriptedServer first(std::move(frames));
    ASSERT_NE(first.port(), 0U);
    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", first.port()).has_value());
    const auto answered = client.unary("/echo/Echo", BufferView(std::string_view("x")));
    ASSERT_TRUE(answered.has_value()) << tinyrpc::to_string(answered.error());
    EXPECT_EQ(answered.value().status, GrpcStatus::Ok);

    std::string raised;
    tinyrpc::http2::internal::detail::append_integer(raised, 4096, 5, 0x20U);
    raised += response_head_block();
    std::vector<std::string> fresh_frames;
    fresh_frames.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS, 1, raised));
    fresh_frames.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS | FLAG_END_STREAM, 1,
                                       encoder.encode({{"grpc-status", "0"}})));
    ScriptedServer second(std::move(fresh_frames));
    ASSERT_NE(second.port(), 0U);
    ASSERT_TRUE(client.connect("127.0.0.1", second.port()).has_value());
    const auto reconnected = client.unary("/echo/Echo", BufferView(std::string_view("x")));
    ASSERT_TRUE(reconnected.has_value()) << tinyrpc::to_string(reconnected.error());
    EXPECT_EQ(reconnected.value().status, GrpcStatus::Ok);
}

// Bytes thrown away still counted against the connection's window when they arrived, so the
// credit goes back even though the stream they came on is refused. Nothing else in this test
// spends credit: both answers are trailers only.
TEST(Http2ClientWireTest, ReturnsConnectionCreditForABodyItThrowsAway) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    tinyrpc::http2::internal::HpackEncoder encoder;
    std::vector<std::string> frames;
    frames.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS, 1, response_head_block()));
    frames.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS | FLAG_END_STREAM, 1,
                                 encoder.encode({{"grpc-status", "0"}})));
    std::vector<std::string> later;
    later.push_back(frame_bytes(FrameType::Data, 0, 1, std::string_view("late")));
    later.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS, 3, response_head_block()));
    later.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS | FLAG_END_STREAM, 3,
                                encoder.encode({{"grpc-status", "0"}})));
    ScriptedServer server(std::move(frames), std::move(later));
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(h2_connected.has_value()) << tinyrpc::to_string(h2_connected.error());

    const auto first = client.unary("/echo/Echo", BufferView(std::string_view("x")));
    ASSERT_TRUE(first.has_value()) << tinyrpc::to_string(first.error());
    const auto second = client.unary("/echo/Echo", BufferView(std::string_view("x")));
    ASSERT_TRUE(second.has_value()) << tinyrpc::to_string(second.error());
    EXPECT_EQ(second.value().status, GrpcStatus::Ok);

    const std::optional<ScriptedServer::Reset> reset = server.wait_for_reset(1, 2000);
    ASSERT_TRUE(reset.has_value()) << "the thrown away body was never refused";
    EXPECT_EQ(reset->error,
              static_cast<std::uint32_t>(tinyrpc::http2::internal::FrameError::StreamClosed));
    EXPECT_EQ(server.connection_credit(), 4U);
    // NOLINTEND(bugprone-unchecked-optional-access)
}

// The read side of the streamed verbs. A handle waits for the answer and decodes it exactly the way
// a unary call does -- the framing, the coding and the status are not a caller's to reassemble --
// and the stream leaves the table with it, so the handle is spent afterwards.
TEST(Http2ClientWireTest, ReadsTheAnswerThroughTheStreamHandle) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    tinyrpc::http2::internal::HpackEncoder encoder;
    std::vector<std::string> frames;
    frames.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS, 1, response_head_block()));
    frames.push_back(
        frame_bytes(FrameType::Data, 0, 1,
                    tinyrpc::http2::encode_grpc_message(BufferView(std::string_view("answered")))));
    frames.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS | FLAG_END_STREAM, 1,
                                 encoder.encode({{"grpc-status", "0"}})));
    ScriptedServer server(std::move(frames));
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(h2_connected.has_value()) << tinyrpc::to_string(h2_connected.error());

    auto opened = client.open_stream("/echo/Echo");
    ASSERT_TRUE(opened.has_value()) << tinyrpc::to_string(opened.error());
    const std::uint32_t stream_id = opened.value().id();
    const auto framed = client.encode_request_message(BufferView(std::string_view("ask")));
    ASSERT_TRUE(framed.has_value()) << tinyrpc::to_string(framed.error());
    ASSERT_TRUE(opened.value().send(BufferView(framed.value())).has_value());
    ASSERT_TRUE(opened.value().finish().has_value());

    const auto answered = opened.value().recv();
    ASSERT_TRUE(answered.has_value()) << tinyrpc::to_string(answered.error());
    EXPECT_EQ(answered.value().status, GrpcStatus::Ok);
    EXPECT_EQ(answered.value().message, "answered");

    const std::optional<ScriptedServer::Body> body = server.wait_for_body(stream_id, 2000);
    ASSERT_TRUE(body.has_value()) << "the request never reached the peer";
    // The framed message, and the empty frame that says the body is over: what the payload bytes
    // are counted without is the prefix the caller never wrote.
    EXPECT_EQ(body->frames, 2);
    EXPECT_EQ(body->bytes, static_cast<std::size_t>(tinyrpc::http2::GRPC_PREFIX_SIZE) + 3U);
    EXPECT_TRUE(body->ended);

    const auto again = opened.value().recv();
    ASSERT_FALSE(again.has_value()) << "the answer took the stream out of the table";
    EXPECT_EQ(again.error(), tinyrpc::ErrorCode::INVALID_ARGUMENT);
    // NOLINTEND(bugprone-unchecked-optional-access)
}

// A request head the peer's frame size cannot hold goes out as HEADERS plus CONTINUATION. The peer
// takes 16 KiB frames -- the smallest a peer may announce -- and a caller with a handful of large
// metadata values is a call this client used to refuse locally over that size, before a byte was
// written.
TEST(Http2ClientWireTest, SplitsARequestHeadThePeerFrameSizeCannotHold) {
    tinyrpc::http2::internal::HpackEncoder encoder;
    std::vector<std::string> frames;
    frames.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS, 1, response_head_block()));
    frames.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS | FLAG_END_STREAM, 1,
                                 encoder.encode({{"grpc-status", "0"}})));
    ScriptedServer server(std::move(frames));
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(connected.has_value()) << tinyrpc::to_string(connected.error());

    std::vector<tinyrpc::http2::HeaderField> metadata;
    for (int index = 0; index < 6; ++index) {
        tinyrpc::http2::HeaderField field;
        field.name = "x-trace-" + std::to_string(index);
        field.value = std::string(3000, 't');
        metadata.push_back(std::move(field));
    }
    auto opened = client.open_stream("/echo/Echo", metadata);
    ASSERT_TRUE(opened.has_value()) << tinyrpc::to_string(opened.error());

    const auto framed = client.encode_request_message(BufferView(std::string_view("ask")));
    ASSERT_TRUE(framed.has_value()) << tinyrpc::to_string(framed.error());
    ASSERT_TRUE(opened.value().send(BufferView(framed.value())).has_value());
    ASSERT_TRUE(opened.value().finish().has_value());
    const auto answered = opened.value().recv();
    ASSERT_TRUE(answered.has_value()) << tinyrpc::to_string(answered.error());
    EXPECT_EQ(answered.value().status, GrpcStatus::Ok);
    ASSERT_TRUE(server.wait_for_body(1, 2000).has_value()) << "the request never reached the peer";

    // Header type 1 on stream 1, then continuation type 9 on the same stream: the block was
    // written as more than one frame.
    const std::string types = server.frame_types();
    EXPECT_NE(types.find("1b"), std::string::npos) << "the head is missing: " << types;
    EXPECT_NE(types.find("9b"), std::string::npos) << "no CONTINUATION carried the rest: " << types;
}

// Fragmentation has a ceiling of its own: a caller cannot make one open write without bound.
TEST(Http2ClientWireTest, RefusesARequestHeadBeyondItsOwnCeiling) {
    ScriptedServer server({});
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(connected.has_value()) << tinyrpc::to_string(connected.error());

    std::vector<tinyrpc::http2::HeaderField> metadata;
    tinyrpc::http2::HeaderField huge;
    huge.name = "x-huge";
    huge.value = std::string(70U * 1024U, 'h');
    metadata.push_back(std::move(huge));
    const auto opened = client.open_stream("/echo/Echo", metadata);
    ASSERT_FALSE(opened.has_value());
    EXPECT_EQ(opened.error(), tinyrpc::ErrorCode::LIMIT_EXCEEDED);
}

// One message is the shape an answer has here. A peer that sends two is told so: handing back the
// first and dropping the rest would be a truncation the caller could not see.
TEST(Http2ClientWireTest, RefusesAnAnswerThatCarriesTwoMessages) {
    std::vector<std::string> frames;
    frames.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS, 1, response_head_block()));
    std::string payload =
        tinyrpc::http2::encode_grpc_message(BufferView(std::string_view("first")));
    payload += tinyrpc::http2::encode_grpc_message(BufferView(std::string_view("second")));
    frames.push_back(frame_bytes(FrameType::Data, FLAG_END_STREAM, 1, payload));
    ScriptedServer server(std::move(frames));
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(h2_connected.has_value()) << tinyrpc::to_string(h2_connected.error());

    const auto answered = client.unary("/echo/Echo", BufferView(std::string_view("x")));
    ASSERT_FALSE(answered.has_value()) << "an answer of two messages was read as one";
    EXPECT_EQ(answered.error(), tinyrpc::ErrorCode::NOT_SUPPORTED);
}

// Two answers on one connection arriving as one interleaved run of frames: a whole block for one
// stream, DATA for another, then the first stream's trailers. Each stream's answer is assembled
// from its own frames and neither is confused for the other's.
TEST(Http2ClientWireTest, AnswersTwoStreamsWhoseFramesInterleave) {
    tinyrpc::http2::internal::HpackEncoder encoder;
    std::vector<std::string> frames;
    frames.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS, 1, response_head_block()));
    frames.push_back(
        frame_bytes(FrameType::Data, FLAG_END_STREAM, 3,
                    tinyrpc::http2::encode_grpc_message(BufferView(std::string_view("three")))));
    frames.push_back(frame_bytes(FrameType::Headers, FLAG_END_HEADERS | FLAG_END_STREAM, 1,
                                 encoder.encode({{"grpc-status", "0"}})));
    // Written once stream 3's own request is in: an answer cannot precede the request it answers,
    // and this client now reads the wire as it arrives rather than when a call gets round to it.
    ScriptedServer server({}, std::move(frames), 3);
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(h2_connected.has_value()) << tinyrpc::to_string(h2_connected.error());

    auto first = client.open_stream("/echo/One");
    ASSERT_TRUE(first.has_value()) << tinyrpc::to_string(first.error());
    auto second = client.open_stream("/echo/Two");
    ASSERT_TRUE(second.has_value()) << tinyrpc::to_string(second.error());
    EXPECT_EQ(first.value().id() + 2U, second.value().id());

    // The first stream's answer is a head and trailers with no message between them, and the second
    // stream's is one message with no trailers: read in that order off the same connection.
    const auto one = first.value().recv();
    ASSERT_TRUE(one.has_value()) << tinyrpc::to_string(one.error());
    EXPECT_EQ(one.value().status, GrpcStatus::Ok);
    EXPECT_TRUE(one.value().message.empty());
    const auto three = second.value().recv();
    ASSERT_TRUE(three.has_value()) << tinyrpc::to_string(three.error());
    EXPECT_EQ(three.value().status, GrpcStatus::Ok);
    EXPECT_EQ(three.value().message, "three");
}

// A header block is not interrupted -- RFC 9113 section 6.2 lets nothing but CONTINUATION between
// HEADERS and END_HEADERS, on any stream -- so a peer that puts another stream's DATA inside one is
// a connection error rather than a block stitched together across a stream that had its own frames
// to carry.
TEST(Http2ClientWireTest, RefusesAFrameThatInterruptsAHeaderBlock) {
    const std::string head = response_head_block();
    const std::size_t split = head.size() / 2;
    std::vector<std::string> frames;
    frames.push_back(frame_bytes(FrameType::Headers, 0, 1, head.substr(0, split)));
    frames.push_back(
        frame_bytes(FrameType::Data, FLAG_END_STREAM, 3,
                    tinyrpc::http2::encode_grpc_message(BufferView(std::string_view("three")))));
    frames.push_back(frame_bytes(FrameType::Continuation, FLAG_END_HEADERS, 1, head.substr(split)));
    // Written once stream 3's own request is in: the interruption has to be a frame the peer could
    // have sent, and a frame on a stream the client has not opened yet is refused before the block
    // it interrupts is looked at.
    ScriptedServer server({}, std::move(frames), 3);
    ASSERT_NE(server.port(), 0U);
    Client client;
    const Expected<void> h2_connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(h2_connected.has_value()) << tinyrpc::to_string(h2_connected.error());

    auto first = client.open_stream("/echo/One");
    ASSERT_TRUE(first.has_value()) << tinyrpc::to_string(first.error());
    auto second = client.open_stream("/echo/Two");
    ASSERT_TRUE(second.has_value()) << tinyrpc::to_string(second.error());

    const auto one = first.value().recv();
    ASSERT_FALSE(one.has_value()) << "a frame was read inside a header block";
    EXPECT_EQ(one.error(), tinyrpc::ErrorCode::HTTP2_PROTOCOL_ERROR);
}

}  // namespace