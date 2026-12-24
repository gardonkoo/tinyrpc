// A streaming method answering over gRPC: the HTTP/2 stream handed to the service table, the
// handler reading and writing it, and the endpoint writing what the handler produced. The two
// halves meet in `RpcServer::invoke_stream`, and these cases drive the wire by hand so the
// answer is observed as frames rather than through a client that would smooth over where they
// fell.
#include "tinyrpc/rpc/grpc_bridge.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <atomic>
#include <chrono>  // IWYU pragma: keep -- <thread> already names its symbols
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "raw_h2_peer.hpp"
#include "tinyrpc/concurrency/thread_pool.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/internal/frame.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::Expected;
using tinyrpc::http2::GrpcStream;
using tinyrpc::http2::Http2Server;
using tinyrpc::rpc::GrpcBridge;
using tinyrpc::rpc::RpcServer;

namespace raw_h2 = ::tinyrpc::http2::internal;

std::string grpc_message(std::string_view payload) {
    return tinyrpc::http2::encode_grpc_message(BufferView(payload));
}

template <typename Predicate>
bool eventually(Predicate predicate, std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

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

class GrpcServerStreamTest : public ::testing::Test {
protected:
    // What the parked handler learned: that it reached the recv() a shutdown has to interrupt,
    // and what that recv() answered once the call was over.
    struct ParkedReport {
        std::atomic<int> parked{0};
        std::atomic<int> woke{0};
        std::atomic<int> recv_error{0};
    };

    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        Http2Server::Options options;
        pool_ = std::make_shared<tinyrpc::ThreadPool>();
        ASSERT_TRUE(pool_->start().has_value());
        options.handler_pool = pool_;
        server_ = std::make_unique<Http2Server>(reactor_, options);

        RpcServer::Options rpc_options;
        rpc_options.worker_count = 2;
        rpc_ = std::make_unique<RpcServer>(1, rpc_options);
        // One message in, three out: the shape of a server-streaming method, and the smallest
        // one that proves an answer may be longer than the request.
        ASSERT_TRUE(rpc_->register_stream_service(
                            "Streams.Server",
                            [](RpcServer::ServerStream stream) {
                                Buffer request;
                                const Expected<bool> received = stream.recv(request);
                                if (!received.has_value() || !received.value()) {
                                    (void)stream.finish();
                                    return;
                                }
                                for (int index = 0; index < 3; ++index) {
                                    const std::string answer =
                                        std::string("frame:") + std::to_string(index) + ":" +
                                        std::string(request.as_string_view());
                                    if (!stream.send(BufferView(answer))) {
                                        return;
                                    }
                                }
                                (void)stream.finish();
                            })
                        .has_value());
        // An answer that does not wait for a request at all: a watch is opened and answered.
        ASSERT_TRUE(
            rpc_->register_stream_service("Streams.Feed",
                                          [](RpcServer::ServerStream stream) {
                                              (void)stream.send(BufferView(std::string("first")));
                                              (void)stream.send(BufferView(std::string("second")));
                                              (void)stream.finish();
                                          })
                .has_value());
        // A call that parks in recv() waiting for a message the peer never sends: only the
        // transport's own fail() can end it, which is what a shutdown has to reach.
        const std::shared_ptr<ParkedReport> parked = parked_;
        ASSERT_TRUE(rpc_->register_stream_service(
                            "Streams.Parked",
                            [parked](RpcServer::ServerStream stream) {
                                Buffer first;
                                const Expected<bool> got = stream.recv(first);
                                if (!got.has_value() || !got.value()) {
                                    parked->recv_error.store(
                                        got.has_value() ? 0 : static_cast<int>(got.error()));
                                    parked->woke.store(1, std::memory_order_release);
                                    return;
                                }
                                parked->parked.store(1, std::memory_order_release);
                                Buffer again;
                                const Expected<bool> woken = stream.recv(again);
                                parked->recv_error.store(
                                    woken.has_value() ? 0 : static_cast<int>(woken.error()));
                                parked->woke.store(1, std::memory_order_release);
                            })
                        .has_value());
        ASSERT_TRUE(rpc_->start("127.0.0.1", 0).has_value());
        rpc_->start_background();

        bridge_ = std::make_unique<GrpcBridge>(*rpc_);
        server_->route_stream("/Streams.Server/Watch",
                              [this](GrpcStream stream) { bridge_->serve(std::move(stream)); });
        server_->route_stream("/Streams.Feed/Tail",
                              [this](GrpcStream stream) { bridge_->serve(std::move(stream)); });
        // Routed, but nothing answers to the name: the refusal is the service table's. A path that
        // is not routed at all is a unary request, which c1's own cases cover.
        server_->route_stream("/Streams.Missing/Watch",
                              [this](GrpcStream stream) { bridge_->serve(std::move(stream)); });
        server_->route_stream("/Streams.Parked/Watch",
                              [this](GrpcStream stream) { bridge_->serve(std::move(stream)); });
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
        rpc_->stop();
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

    DefaultReactor reactor_;
    std::shared_ptr<tinyrpc::ThreadPool> pool_;
    std::unique_ptr<Http2Server> server_;
    std::unique_ptr<RpcServer> rpc_;
    std::unique_ptr<GrpcBridge> bridge_;
    std::shared_ptr<ParkedReport> parked_ = std::make_shared<ParkedReport>();
    std::vector<tinyrpc::FdGuard> socket_;
    std::thread loop_;
};

TEST_F(GrpcServerStreamTest, AnswersARequestWithMoreThanOneMessage) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/Streams.Server/Watch"));
    ASSERT_TRUE(peer->data(1, grpc_message("hello"), false));
    ASSERT_TRUE(peer->pump_until(
        [&] { return peer->stream_closed(1) && messages_on(*peer, 1).size() == 3U; }));
    const std::vector<std::string> replies = messages_on(*peer, 1);
    ASSERT_EQ(replies.size(), 3U);
    EXPECT_EQ(replies[0], "frame:0:hello");
    EXPECT_EQ(replies[2], "frame:2:hello");
    EXPECT_EQ(peer->grpc_status(1), 0);
}

TEST_F(GrpcServerStreamTest, AnswersAStreamThatCarriesNoRequest) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/Streams.Feed/Tail"));
    ASSERT_TRUE(peer->pump_until(
        [&] { return peer->stream_closed(1) && messages_on(*peer, 1).size() == 2U; }));
    const std::vector<std::string> replies = messages_on(*peer, 1);
    ASSERT_EQ(replies.size(), 2U);
    EXPECT_EQ(replies[0], "first");
    EXPECT_EQ(replies[1], "second");
    EXPECT_EQ(peer->grpc_status(1), 0);
}

TEST_F(GrpcServerStreamTest, RefusesAPathWhoseServiceIsNotRegistered) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/Streams.Missing/Watch"));
    ASSERT_TRUE(peer->pump_until([&] { return peer->stream_closed(1); }));
    EXPECT_NE(peer->grpc_status(1), 0);
}

// A handler waiting for a message the peer will never send is only reachable through the
// transport it is parked in. Shutdown has to hand the cancellation to that transport, or the
// worker stays inside the task until the grace timeout and the pool that owns it outlives the
// server that owned it.
TEST_F(GrpcServerStreamTest, ShutdownWakesAHandlerParkedInTheTransport) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/Streams.Parked/Watch"));
    ASSERT_TRUE(peer->data(1, grpc_message("hello"), false));
    ASSERT_TRUE(
        eventually([this] { return parked_->parked.load(std::memory_order_acquire) == 1; }));

    const auto started = std::chrono::steady_clock::now();
    rpc_->stop();
    const auto waited = std::chrono::steady_clock::now() - started;

    // Well inside THREAD_POOL_STOP_GRACE_MS: the worker was woken, not collected by a timeout.
    EXPECT_LT(waited, std::chrono::seconds(2));
    EXPECT_EQ(parked_->woke.load(std::memory_order_acquire), 1);
    EXPECT_NE(parked_->recv_error.load(std::memory_order_acquire), 0);
}

}  // namespace
