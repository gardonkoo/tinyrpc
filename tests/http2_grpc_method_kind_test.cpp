// A gRPC method has one of four shapes, and the wire does not say which: a caller's frames look the
// same whether it means to send one message or a hundred. So the route declares the shape and the
// endpoint holds the caller to it -- a server-streaming method takes one request message, a
// client-streaming one answers once, a path declared unary is not a stream at all, and only a bidi
// method leaves both directions open. Checking it here is what keeps a shape error from reaching a
// handler that would have to guess what to do about it.
#include "test_socket_compat.hpp"
#include "tinyrpc/http2/grpc.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "raw_h2_peer.hpp"
#include "tinyrpc/concurrency/thread_pool.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/internal/frame.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::http2::GrpcMethodKind;
using tinyrpc::http2::GrpcStatus;
using tinyrpc::http2::GrpcStream;
using tinyrpc::http2::Http2Server;

namespace raw_h2 = ::tinyrpc::http2::internal;

std::string grpc_message(std::string_view payload) {
    return tinyrpc::http2::encode_grpc_message(BufferView(payload));
}

// The messages one stream has carried so far, in order: a message can span DATA frames, so the
// payloads are joined before the prefixes are read.
std::vector<std::string> messages_on(const tinyrpc::test::RawH2Peer& peer,
                                     std::uint32_t stream_id) {
    std::string joined;
    for (const auto& frame : peer.frames()) {
        if (frame.type == raw_h2::FrameType::Data && frame.stream_id == stream_id) {
            joined.append(frame.payload);
        }
    }
    std::vector<std::string> messages;
    std::size_t offset = 0;
    while (joined.size() - offset >= tinyrpc::http2::GRPC_PREFIX_SIZE) {
        const auto* bytes = reinterpret_cast<const unsigned char*>(joined.data() + offset);
        const std::size_t length = (static_cast<std::size_t>(bytes[1]) << 24U) |
                                   (static_cast<std::size_t>(bytes[2]) << 16U) |
                                   (static_cast<std::size_t>(bytes[3]) << 8U) |
                                   static_cast<std::size_t>(bytes[4]);
        if (joined.size() - offset - tinyrpc::http2::GRPC_PREFIX_SIZE < length) {
            break;
        }
        messages.emplace_back(joined, offset + tinyrpc::http2::GRPC_PREFIX_SIZE, length);
        offset += tinyrpc::http2::GRPC_PREFIX_SIZE + length;
    }
    return messages;
}

// What each handler learned about the shape it was served as, and about the writes its own
// declaration refused: neither is visible from outside the call.
struct Report {
    std::atomic<int> kind{-1};
    std::atomic<int> parked{0};
    std::atomic<int> ran{0};
    std::atomic<int> received{0};
    std::atomic<int> first_ok{0};
    std::atomic<int> second_error{0};
};

// Holds a handler open after its one request so a second request message arrives on a call that is
// still there, which is the only way to observe the refusal rather than a reset stream.
class Gate {
public:
    void enter() {
        std::unique_lock<std::mutex> lock(mutex_);
        entered_ = true;
        ready_.notify_all();
        ready_.wait(lock, [this] { return open_; });
    }

    bool wait_entered() {
        std::unique_lock<std::mutex> lock(mutex_);
        return ready_.wait_for(lock, std::chrono::seconds(3), [this] { return entered_; });
    }

    void open() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            open_ = true;
        }
        ready_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable ready_;
    bool entered_ = false;
    bool open_ = false;
};

class GrpcMethodKindTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        Http2Server::Options options;
        pool_ = std::make_shared<tinyrpc::ThreadPool>();
        ASSERT_TRUE(pool_->start().has_value());
        options.handler_pool = pool_;
        server_ = std::make_unique<Http2Server>(reactor_, options);

        const std::shared_ptr<Report> server_side = server_report_;
        const std::shared_ptr<Gate> gate = gate_;
        // One request, any number of answers -- and the request is where the shape bites.
        server_->route_stream(
            "/Kinds.Server/One",
            [server_side, gate](GrpcStream stream) {
                server_side->kind.store(static_cast<int>(stream.kind()));
                Buffer request;
                const Expected<bool> received = stream.recv(request);
                if (!received.has_value()) {
                    (void)stream.fail(received.error());
                    return;
                }
                server_side->parked.store(1);
                gate->enter();
                (void)stream.send(BufferView(std::string("answer")));
                (void)stream.finish();
            },
            GrpcMethodKind::ServerStreaming);

        const std::shared_ptr<Report> client_side = client_report_;
        // Many requests, exactly one answer: the second write is the handler disagreeing with its
        // own declaration, and it is refused where it happens.
        server_->route_stream(
            "/Kinds.Client/Many",
            [client_side](GrpcStream stream) {
                client_side->kind.store(static_cast<int>(stream.kind()));
                Buffer message;
                int count = 0;
                for (;;) {
                    const Expected<bool> received = stream.recv(message);
                    if (!received.has_value()) {
                        (void)stream.fail(received.error());
                        return;
                    }
                    if (!received.value()) {
                        break;
                    }
                    count += 1;
                }
                client_side->received.store(count);
                const Expected<void> first = stream.send(BufferView(std::string("only")));
                client_side->first_ok.store(first.has_value() ? 1 : 0);
                const Expected<void> second = stream.send(BufferView(std::string("again")));
                client_side->second_error.store(second.has_value()
                                                    ? 0
                                                    : static_cast<int>(second.error()));
                (void)stream.finish();
            },
            GrpcMethodKind::ClientStreaming);

        const std::shared_ptr<Report> unary_side = unary_report_;
        // A unary method declared on the streaming table: no handler should ever run for it.
        server_->route_stream(
            "/Kinds.Unary/Plain",
            [unary_side](GrpcStream stream) {
                unary_side->ran.store(1);
                (void)stream.finish();
            },
            GrpcMethodKind::Unary);

        // Neither direction bounded: what every route was served as before the table existed.
        server_->route_stream(
            "/Kinds.Bidi/Talk",
            [](GrpcStream stream) {
                Buffer message;
                for (;;) {
                    const Expected<bool> received = stream.recv(message);
                    if (!received.has_value()) {
                        (void)stream.fail(received.error());
                        return;
                    }
                    if (!received.value()) {
                        break;
                    }
                    if (!stream.send(BufferView(message.as_string_view())).has_value()) {
                        return;
                    }
                }
                (void)stream.finish();
            },
            GrpcMethodKind::Bidi);

        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_->stop();
        pool_->stop();
    }

    std::unique_ptr<tinyrpc::test::RawH2Peer> connect_peer() {
        auto socket = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
        EXPECT_TRUE(socket.has_value());
        if (!socket.has_value()) {
            return nullptr;
        }
        auto peer = std::make_unique<tinyrpc::test::RawH2Peer>(socket->get());
        EXPECT_TRUE(peer->handshake());
        socket_.push_back(std::move(socket.value()));
        return peer;
    }

    std::shared_ptr<Report> server_report_ = std::make_shared<Report>();
    std::shared_ptr<Report> client_report_ = std::make_shared<Report>();
    std::shared_ptr<Report> unary_report_ = std::make_shared<Report>();
    std::shared_ptr<Gate> gate_ = std::make_shared<Gate>();
    DefaultReactor reactor_;
    std::shared_ptr<tinyrpc::ThreadPool> pool_;
    std::unique_ptr<Http2Server> server_;
    std::vector<tinyrpc::FdGuard> socket_;
    std::thread loop_;
};

TEST_F(GrpcMethodKindTest, RefusesASecondRequestToAServerStreamingMethod) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/Kinds.Server/One"));
    ASSERT_TRUE(peer->data(1, grpc_message("one"), false));
    ASSERT_TRUE(gate_->wait_entered());
    EXPECT_EQ(server_report_->kind.load(), static_cast<int>(GrpcMethodKind::ServerStreaming));
    // A second request message on a method that takes one: the call is answered INVALID_ARGUMENT
    // rather than handing the handler something its shape has no room for.
    ASSERT_TRUE(peer->data(1, grpc_message("two"), false));
    ASSERT_TRUE(peer->pump_until([&] { return peer->stream_closed(1); }));
    EXPECT_EQ(peer->grpc_status(1), static_cast<int>(GrpcStatus::InvalidArgument));
    EXPECT_EQ(peer->grpc_message(1), "this method takes one request message");
    gate_->open();
}

TEST_F(GrpcMethodKindTest, RefusesASecondAnswerToAClientStreamingMethod) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/Kinds.Client/Many"));
    ASSERT_TRUE(peer->data(1, grpc_message("a"), false));
    ASSERT_TRUE(peer->data(1, grpc_message("b"), false));
    ASSERT_TRUE(peer->data(1, grpc_message("c"), true));
    ASSERT_TRUE(peer->pump_until([&] { return peer->stream_closed(1); }));
    // Many requests went in, one answer came out, and the second write was refused inside the
    // handler -- which then ended the call normally.
    EXPECT_EQ(client_report_->kind.load(), static_cast<int>(GrpcMethodKind::ClientStreaming));
    EXPECT_EQ(client_report_->received.load(), 3);
    EXPECT_EQ(client_report_->first_ok.load(), 1);
    EXPECT_EQ(client_report_->second_error.load(), static_cast<int>(ErrorCode::INVALID_ARGUMENT));
    const std::vector<std::string> replies = messages_on(*peer, 1);
    ASSERT_EQ(replies.size(), 1U);
    EXPECT_EQ(replies.front(), "only");
    EXPECT_EQ(peer->grpc_status(1), 0);
}

TEST_F(GrpcMethodKindTest, RefusesAStreamOnAUnaryMethod) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/Kinds.Unary/Plain"));
    // Answered as soon as the call arrives: a method declared unary has no stream shape, and
    // saying so is better than starting a handler and hoping the caller stops sending.
    ASSERT_TRUE(peer->pump_until([&] { return peer->stream_closed(1); }));
    EXPECT_EQ(peer->grpc_status(1), static_cast<int>(GrpcStatus::Unimplemented));
    EXPECT_EQ(peer->grpc_message(1), "a unary method has no stream shape");
    EXPECT_EQ(unary_report_->ran.load(), 0);
}

TEST_F(GrpcMethodKindTest, LeavesBothDirectionsOpenForABidiMethod) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/Kinds.Bidi/Talk"));
    // The same exchange as before the table existed: two requests, two answers, no limit hit.
    ASSERT_TRUE(peer->data(1, grpc_message("x"), false));
    ASSERT_TRUE(peer->pump_until([&] { return messages_on(*peer, 1).size() == 1U; }));
    ASSERT_TRUE(peer->data(1, grpc_message("y"), true));
    ASSERT_TRUE(peer->pump_until([&] { return peer->stream_closed(1); }));
    const std::vector<std::string> replies = messages_on(*peer, 1);
    ASSERT_EQ(replies.size(), 2U);
    EXPECT_EQ(replies[0], "x");
    EXPECT_EQ(replies[1], "y");
    EXPECT_EQ(peer->grpc_status(1), 0);
}

}  // namespace
