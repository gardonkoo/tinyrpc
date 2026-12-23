// A client-streaming call over gRPC: the peer sends messages until it half-closes, the endpoint
// answers once, and the trailers follow. The direction that c1 and c2 did not exercise is the
// request one -- every earlier case sent at most one message and relied on the half-close to
// frame it -- so these cases drive the wire by hand and count what the handler read.
#include "tinyrpc/rpc/grpc_bridge.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <condition_variable>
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

// Every byte of window the endpoint handed back on one stream. A client-streaming request is
// credited as its handler reads it, so this is how the case sees that rule from outside.
std::size_t credit_on(const tinyrpc::test::RawH2Peer& peer, std::uint32_t stream_id) {
    std::size_t granted = 0;
    for (const auto& frame : peer.frames()) {
        if (frame.type == raw_h2::FrameType::WindowUpdate && frame.stream_id == stream_id) {
            const auto increment = raw_h2::parse_window_update(BufferView(frame.payload));
            if (increment.has_value()) {
                granted += increment.value();
            }
        }
    }
    return granted;
}

// A handler parked before it reads: what a slow reader looks like from the peer's side, and what
// the credit rule is about.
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

class GrpcClientStreamTest : public ::testing::Test {
protected:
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
        // The shape of a client-streaming method: read until the peer is done, answer once. The
        // handler blocks in recv() between messages, which is why it runs on a worker.
        ASSERT_TRUE(rpc_->register_stream_service("Streams.Collect",
                                                  [](RpcServer::ServerStream stream) {
                                                      std::string joined;
                                                      Buffer message;
                                                      for (;;) {
                                                          const Expected<bool> received =
                                                              stream.recv(message);
                                                          if (!received.has_value()) {
                                                              (void)stream.fail(received.error());
                                                              return;
                                                          }
                                                          if (!received.value()) {
                                                              break;
                                                          }
                                                          joined.append(message.as_string_view());
                                                      }
                                                      (void)stream.send(BufferView(joined));
                                                      (void)stream.finish();
                                                  })
                        .has_value());
        // The same shape, parked on request before it reads a byte.
        const std::shared_ptr<Gate> gate = gate_;
        ASSERT_TRUE(rpc_->register_stream_service("Streams.Gated",
                                                  [gate](RpcServer::ServerStream stream) {
                                                      gate->enter();
                                                      std::string joined;
                                                      Buffer message;
                                                      for (;;) {
                                                          const Expected<bool> received =
                                                              stream.recv(message);
                                                          if (!received.has_value()) {
                                                              (void)stream.fail(received.error());
                                                              return;
                                                          }
                                                          if (!received.value()) {
                                                              break;
                                                          }
                                                          joined.append(message.as_string_view());
                                                      }
                                                      (void)stream.send(BufferView(joined));
                                                      (void)stream.finish();
                                                  })
                        .has_value());
        ASSERT_TRUE(rpc_->start("127.0.0.1", 0).has_value());
        rpc_->start_background();

        bridge_ = std::make_unique<GrpcBridge>(*rpc_);
        server_->route_stream("/Streams.Collect/Gather",
                              [this](GrpcStream stream) { bridge_->serve(std::move(stream)); });
        server_->route_stream("/Streams.Gated/Gather",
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

    std::shared_ptr<Gate> gate_ = std::make_shared<Gate>();
    DefaultReactor reactor_;
    std::shared_ptr<tinyrpc::ThreadPool> pool_;
    std::unique_ptr<Http2Server> server_;
    std::unique_ptr<RpcServer> rpc_;
    std::unique_ptr<GrpcBridge> bridge_;
    std::vector<tinyrpc::FdGuard> socket_;
    std::thread loop_;
};

TEST_F(GrpcClientStreamTest, AnswersOnceAfterThePeerHalfCloses) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/Streams.Collect/Gather"));
    ASSERT_TRUE(peer->data(1, grpc_message("alpha"), false));
    ASSERT_TRUE(peer->data(1, grpc_message("beta"), false));
    ASSERT_TRUE(peer->data(1, grpc_message("gamma"), true));
    ASSERT_TRUE(peer->pump_until([&] { return peer->stream_closed(1); }));
    const std::vector<std::string> replies = messages_on(*peer, 1);
    ASSERT_EQ(replies.size(), 1U);
    EXPECT_EQ(replies[0], "alphabetagamma");
    EXPECT_EQ(peer->grpc_status(1), 0);
}

TEST_F(GrpcClientStreamTest, SaysNothingBeforeTheHalfClose) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/Streams.Collect/Gather"));
    ASSERT_TRUE(peer->data(1, grpc_message("one"), false));
    // A method that answers once cannot answer yet: the half-close is what says the request is
    // complete, so nothing may be written while the peer is still sending.
    (void)peer->pump(150, true);
    EXPECT_TRUE(messages_on(*peer, 1).empty());
    EXPECT_FALSE(peer->stream_closed(1));
    ASSERT_TRUE(peer->data(1, grpc_message("two"), true));
    ASSERT_TRUE(peer->pump_until([&] { return peer->stream_closed(1); }));
    const std::vector<std::string> replies = messages_on(*peer, 1);
    ASSERT_EQ(replies.size(), 1U);
    EXPECT_EQ(replies[0], "onetwo");
    EXPECT_EQ(peer->grpc_status(1), 0);
}

TEST_F(GrpcClientStreamTest, JoinsAMessageSplitAcrossTwoDataFrames) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/Streams.Collect/Gather"));
    const std::string framed = grpc_message("split");
    // The prefix and the first bytes in one frame, the rest in the next: the request direction
    // has the same rule as the reply one, that a message is not a frame.
    ASSERT_TRUE(peer->data(1, std::string_view(framed).substr(0, 3), false));
    ASSERT_TRUE(peer->data(1, std::string_view(framed).substr(3), false));
    ASSERT_TRUE(peer->data(1, grpc_message("tail"), true));
    ASSERT_TRUE(peer->pump_until([&] { return peer->stream_closed(1); }));
    const std::vector<std::string> replies = messages_on(*peer, 1);
    ASSERT_EQ(replies.size(), 1U);
    EXPECT_EQ(replies[0], "splittail");
    EXPECT_EQ(peer->grpc_status(1), 0);
}

TEST_F(GrpcClientStreamTest, AnswersWhenTheRequestCarriesNoMessage) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    // A client-streaming call may carry nothing at all: the half-close is on the HEADERS, and the
    // handler that reads first must be told the request ended rather than be left waiting.
    ASSERT_TRUE(peer->open_call("/Streams.Collect/Gather", {}, 1, true));
    ASSERT_TRUE(peer->pump_until([&] { return peer->stream_closed(1); }));
    const std::vector<std::string> replies = messages_on(*peer, 1);
    ASSERT_EQ(replies.size(), 1U);
    EXPECT_EQ(replies[0], "");
    EXPECT_EQ(peer->grpc_status(1), 0);
}

TEST_F(GrpcClientStreamTest, CreditsTheRequestAsTheHandlerReadsIt) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/Streams.Gated/Gather"));
    ASSERT_TRUE(gate_->wait_entered());
    ASSERT_TRUE(peer->data(1, grpc_message("alpha"), false));
    ASSERT_TRUE(peer->data(1, grpc_message("beta"), false));
    // Two messages are queued and none is read, so the peer is owed nothing yet: its own window,
    // not the endpoint's queue bound, is what has to stop it.
    (void)peer->pump(150, true);
    EXPECT_EQ(credit_on(*peer, 1), 0U);
    EXPECT_FALSE(peer->stream_closed(1));
    gate_->open();
    // What it read comes back as window, counted per message including the prefix the peer spent.
    const std::size_t two_messages =
        (tinyrpc::http2::GRPC_PREFIX_SIZE + 5U) + (tinyrpc::http2::GRPC_PREFIX_SIZE + 4U);
    ASSERT_TRUE(peer->pump_until([&] { return credit_on(*peer, 1) == two_messages; }));
    // Nothing is credited beyond what was read, and the last message is still owed to the handler.
    (void)peer->pump(100, true);
    EXPECT_EQ(credit_on(*peer, 1), two_messages);
    ASSERT_TRUE(peer->data(1, grpc_message("gamma"), true));
    ASSERT_TRUE(peer->pump_until([&] { return peer->stream_closed(1); }));
    const std::vector<std::string> replies = messages_on(*peer, 1);
    ASSERT_EQ(replies.size(), 1U);
    EXPECT_EQ(replies[0], "alphabetagamma");
    EXPECT_EQ(peer->grpc_status(1), 0);
}

}  // namespace
