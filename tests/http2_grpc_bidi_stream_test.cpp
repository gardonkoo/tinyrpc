// A bidirectional call over gRPC: the handler reads and writes while the peer is still sending, its
// half-close ends only the peer's direction, and a write the peer cannot take is refused instead
// of held without bound. The request and reply directions both stream here, which is the one shape
// neither c2 nor c3 exercises.
#include "tinyrpc/rpc/grpc_bridge.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <atomic>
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
#include "tinyrpc/error_code.hpp"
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

// What a handler learned about its own writes, for the cases the peer cannot observe: a refusal
// looks like a status, and which refusal it was is only visible from inside.
struct Report {
    std::atomic<int> after_finish{0};
    std::atomic<int> refused{0};
    std::atomic<int> accepted{0};
};

// Holds a handler open after it has answered: the call is still running with the peer's half
// already closed, which is the state this case has to observe before the trailers go out.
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

class GrpcBidiStreamTest : public ::testing::Test {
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
        // Echo while the peer is still talking: the point of a bidirectional method is that
        // neither side has to finish before the other answers.
        ASSERT_TRUE(
            rpc_->register_stream_service(
                    "Streams.Echo",
                    [](RpcServer::ServerStream stream) {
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
                    })
                .has_value());
        // One message, the end, and then a write that has nowhere to go.
        const std::shared_ptr<Report> sealed_report = report_;
        ASSERT_TRUE(rpc_->register_stream_service(
                            "Streams.Sealed",
                            [sealed_report](RpcServer::ServerStream stream) {
                                (void)stream.send(BufferView(std::string("one")));
                                (void)stream.finish();
                                const Expected<void> after =
                                    stream.send(BufferView(std::string("two")));
                                sealed_report->after_finish.store(
                                    after.has_value() ? 0 : static_cast<int>(after.error()),
                                    std::memory_order_release);
                            })
                        .has_value());
        // The same echo, held open after its answer: the peer's half is closed and the call is
        // not, which is what the endpoint's own end has to be the only thing that closes it.
        const std::shared_ptr<Gate> gate = gate_;
        ASSERT_TRUE(rpc_->register_stream_service("Streams.Slow",
                                                  [gate](RpcServer::ServerStream stream) {
                                                      Buffer message;
                                                      while (stream.recv(message).value_or(false)) {
                                                          (void)stream.send(
                                                              BufferView(message.as_string_view()));
                                                      }
                                                      gate->enter();
                                                      (void)stream.finish();
                                                  })
                        .has_value());
        // A writer the peer never reads for: it keeps writing until the endpoint stops taking it.
        const std::shared_ptr<Report> chatty_report = report_;
        ASSERT_TRUE(rpc_->register_stream_service(
                            "Streams.Chatty",
                            [chatty_report](RpcServer::ServerStream stream) {
                                const std::string chunk(64U * 1024U, 'x');
                                for (int index = 0; index < 512; ++index) {
                                    const Expected<void> sent = stream.send(BufferView(chunk));
                                    if (!sent.has_value()) {
                                        chatty_report->refused.store(static_cast<int>(sent.error()),
                                                                     std::memory_order_release);
                                        (void)stream.fail(sent.error());
                                        return;
                                    }
                                    chatty_report->accepted.fetch_add(1, std::memory_order_acq_rel);
                                }
                                (void)stream.finish();
                            })
                        .has_value());
        ASSERT_TRUE(rpc_->start("127.0.0.1", 0).has_value());
        rpc_->start_background();

        bridge_ = std::make_unique<GrpcBridge>(*rpc_);
        for (const char* path : {"/Streams.Echo/Talk", "/Streams.Sealed/Once",
                                 "/Streams.Chatty/Push", "/Streams.Slow/Talk"}) {
            server_->route_stream(path,
                                  [this](GrpcStream stream) { bridge_->serve(std::move(stream)); });
        }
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

    std::shared_ptr<Report> report_ = std::make_shared<Report>();
    std::shared_ptr<Gate> gate_ = std::make_shared<Gate>();
    DefaultReactor reactor_;
    std::shared_ptr<tinyrpc::ThreadPool> pool_;
    std::unique_ptr<Http2Server> server_;
    std::unique_ptr<RpcServer> rpc_;
    std::unique_ptr<GrpcBridge> bridge_;
    std::vector<tinyrpc::FdGuard> socket_;
    std::thread loop_;
};

TEST_F(GrpcBidiStreamTest, AnswersEachMessageWhileThePeerIsStillSending) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/Streams.Echo/Talk"));
    // One message at a time, each answered before the next is sent: the peer's half is still
    // open, so an answer here can only come from a handler that writes while it reads.
    ASSERT_TRUE(peer->data(1, grpc_message("a"), false));
    ASSERT_TRUE(peer->pump_until([&] { return messages_on(*peer, 1).size() == 1U; }));
    ASSERT_TRUE(peer->data(1, grpc_message("b"), false));
    ASSERT_TRUE(peer->pump_until([&] { return messages_on(*peer, 1).size() == 2U; }));
    ASSERT_TRUE(peer->data(1, grpc_message("c"), true));
    ASSERT_TRUE(peer->pump_until([&] { return peer->stream_closed(1); }));
    const std::vector<std::string> replies = messages_on(*peer, 1);
    ASSERT_EQ(replies.size(), 3U);
    EXPECT_EQ(replies[0], "a");
    EXPECT_EQ(replies[1], "b");
    EXPECT_EQ(replies[2], "c");
    EXPECT_EQ(peer->grpc_status(1), 0);
}

TEST_F(GrpcBidiStreamTest, KeepsTheCallOpenAfterThePeerHalfCloses) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/Streams.Slow/Talk"));
    ASSERT_TRUE(peer->data(1, grpc_message("last"), true));
    ASSERT_TRUE(gate_->wait_entered());
    // The peer is done sending and its answer is already on the wire, yet the call is not over:
    // only the trailers end it, and those are the handler's to cause.
    ASSERT_TRUE(peer->pump_until([&] { return messages_on(*peer, 1).size() == 1U; }));
    EXPECT_EQ(messages_on(*peer, 1).front(), "last");
    EXPECT_FALSE(peer->stream_closed(1));
    gate_->open();
    ASSERT_TRUE(peer->pump_until([&] { return peer->stream_closed(1); }));
    EXPECT_EQ(peer->grpc_status(1), 0);
}

TEST_F(GrpcBidiStreamTest, RefusesAWriteAfterTheHandlerFinished) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/Streams.Sealed/Once"));
    ASSERT_TRUE(peer->pump_until([&] { return peer->stream_closed(1); }));
    // The peer sees the one message it was owed and one status, and the write after the finish
    // was refused where it happened rather than written into a closed stream.
    const std::vector<std::string> replies = messages_on(*peer, 1);
    ASSERT_EQ(replies.size(), 1U);
    EXPECT_EQ(replies[0], "one");
    EXPECT_EQ(peer->grpc_status(1), 0);
    EXPECT_EQ(report_->after_finish.load(std::memory_order_acquire),
              static_cast<int>(tinyrpc::ErrorCode::INVALID_ARGUMENT));
}

TEST_F(GrpcBidiStreamTest, RefusesWritesThePeerWillNotTake) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/Streams.Chatty/Push"));
    // The peer never opens its window, so what the handler writes past it has to be held, and
    // holding it without bound is what this refuses instead.
    // The handler stops on its own -- that is the point -- while the messages it did get through
    // wait for the window. Opening the window is the peer finally reading, and the status is what
    // a refused write looks like from outside.
    ASSERT_TRUE(peer->pump_until(
        [&] { return report_->refused.load(std::memory_order_acquire) != 0; }, 5000));
    EXPECT_EQ(report_->refused.load(std::memory_order_acquire),
              static_cast<int>(tinyrpc::ErrorCode::RESOURCE_EXHAUSTED));
    ASSERT_TRUE(peer->window_update(0, 8U * 1024U * 1024U));
    ASSERT_TRUE(peer->window_update(1, 8U * 1024U * 1024U));
    ASSERT_TRUE(peer->pump_until([&] { return peer->stream_closed(1); }, 5000));
    const int accepted = report_->accepted.load(std::memory_order_acquire);
    // Enough to prove it was not a first-write refusal, and far below what the handler asked to
    // write: the cap is what stopped it.
    EXPECT_GT(accepted, 0);
    EXPECT_LT(accepted, 512);
    EXPECT_EQ(peer->grpc_status(1),
              static_cast<int>(tinyrpc::http2::GrpcStatus::ResourceExhausted));
}

}  // namespace
