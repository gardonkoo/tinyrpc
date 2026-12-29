// The channel's own thread: what it is for, and what a caller stops doing because of it.
//
// Every case here is about the same promise -- a caller of call_async hands its frame over and
// gets its thread back, while everything that needs a socket (resolving, dialing, shaking the
// handshake, writing, reading) happens on the channel's loop. The cases pin that promise from the
// outside: where the stream is built, what a caller can do while a dial is going nowhere, how many
// calls one thread carries at once, and what a dropped future leaves behind.
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/socket_handle.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::FdGuard;
using tinyrpc::rpc::RpcChannel;
using tinyrpc::rpc::RpcServer;
using ChannelClock = RpcChannel::Clock;

std::string text(const Buffer& buffer) {
    const BufferView view = buffer.view();
    return std::string(reinterpret_cast<const char*>(view.data()), view.size());
}

std::chrono::milliseconds elapsed_since(ChannelClock::time_point start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(ChannelClock::now() - start);
}

// Which threads a channel builds its streams on. Guarded rather than a bare vector because the
// writer is the channel's thread and the reader is the test's.
class ThreadRecorder {
public:
    void record() {
        std::lock_guard<std::mutex> lock(mutex_);
        threads_.push_back(std::this_thread::get_id());
    }

    std::vector<std::thread::id> threads() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return threads_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::thread::id> threads_;
};

// Plain TCP that reports the thread it was built on. This is the seam a caller installs with
// set_transport_factory, so it is the one place the caller can see who built the stream.
class RecordingTransport final : public tinyrpc::Transport {
public:
    RecordingTransport(FdGuard socket, std::shared_ptr<ThreadRecorder> recorder)
        : socket_(std::move(socket)), recorder_(std::move(recorder)) {
        recorder_->record();
    }

    tinyrpc::NativeSocket fd() const noexcept override { return socket_.fd(); }

    std::ptrdiff_t read(tinyrpc::MutableBufferView destination) override {
        return socket_.read(destination);
    }

    std::ptrdiff_t write(BufferView source) override { return socket_.write(source); }

    std::ptrdiff_t write_scatter(const BufferView* parts, std::size_t count) override {
        return socket_.write_scatter(parts, count);
    }

private:
    tinyrpc::PlainTransport socket_;
    std::shared_ptr<ThreadRecorder> recorder_;
};

// A backend with one echo service. `hold_ms` spins in the handler, which is what makes calls pile
// up on the client side instead of finishing one after another.
class EchoServer {
public:
    explicit EchoServer(std::uint32_t hold_ms = 0) {
        RpcServer::Options options;
        server_ = std::make_unique<RpcServer>(1, options);
        ready_ = server_
                     ->register_service(
                         "Echo",
                         [hold_ms](std::string_view, BufferView request) -> Expected<Buffer> {
                             if (hold_ms != 0) {
                                 const ChannelClock::time_point until =
                                     ChannelClock::now() + std::chrono::milliseconds(hold_ms);
                                 while (ChannelClock::now() < until) {
                                 }
                             }
                             Buffer response;
                             response.append(request);
                             return response;
                         })
                     .has_value();
        ready_ = ready_ && server_->start("127.0.0.1", 0).has_value();
        if (ready_) {
            server_->start_background();
        }
    }

    ~EchoServer() {
        if (server_ != nullptr) {
            server_->stop();
        }
    }

    EchoServer(const EchoServer&) = delete;
    EchoServer& operator=(const EchoServer&) = delete;

    bool ok() const noexcept { return ready_; }

    std::uint16_t port() const noexcept { return server_->port(); }

private:
    std::unique_ptr<RpcServer> server_;
    bool ready_ = false;
};

// The stream of a call is built where the socket is, not where the caller stands. The factory is
// the only thing a caller installs on that path, so its thread is the proof.
TEST(ClientLoopTest, BuildsTheStreamOnTheChannelThreadNotTheCallers) {
    EchoServer server;
    ASSERT_TRUE(server.ok());

    auto recorder = std::make_shared<ThreadRecorder>();
    const std::thread::id caller = std::this_thread::get_id();

    RpcChannel channel("127.0.0.1", server.port(), 5000);
    channel.set_transport_factory(
        [recorder](FdGuard socket) -> std::unique_ptr<tinyrpc::Transport> {
            return std::make_unique<RecordingTransport>(std::move(socket), recorder);
        });

    const Expected<Buffer> first =
        channel.call("Echo", "Echo", BufferView(std::string_view("one")), 5000);
    ASSERT_TRUE(first.has_value()) << static_cast<int>(first.error());
    ASSERT_EQ(recorder->threads().size(), 1U);
    EXPECT_NE(recorder->threads()[0], caller);

    // A reconnect comes back on the same thread: the loop outlives the connection it drives,
    // which is what makes a retry cheap rather than a new thread per attempt.
    channel.close();
    const Expected<Buffer> second =
        channel.call("Echo", "Echo", BufferView(std::string_view("two")), 5000);
    ASSERT_TRUE(second.has_value()) << static_cast<int>(second.error());
    ASSERT_EQ(recorder->threads().size(), 2U);
    EXPECT_EQ(recorder->threads()[0], recorder->threads()[1]);
}

// An address nothing listens on costs the caller nothing: call_async hands the frame over and
// returns, and another channel on the same thread is served while that dial is still failing.
TEST(ClientLoopTest, HandsTheFrameOverWithoutWaitingForTheDial) {
    EchoServer server;
    ASSERT_TRUE(server.ok());

    // A port nothing listens on: bound once so it is certainly free, then released.
    Expected<FdGuard> probe = tinyrpc::create_tcp_listener("127.0.0.1", 0);
    ASSERT_TRUE(probe.has_value());
    const Expected<std::uint16_t> freed = tinyrpc::bound_port(probe.value().get());
    ASSERT_TRUE(freed.has_value());
    const std::uint16_t unreachable_port = freed.value();
    probe.value().reset();

    // A budget wide enough for the platform's own verdict on a dead address: Windows reports the
    // refusal about two seconds after the SYN went out, where a Linux peer resets at once. The
    // budget is a ceiling here, not a stopwatch -- what the case proves is that the dial ended on
    // its own, well before it.
    constexpr std::uint32_t kDialBudgetMs = 8000;

    RpcChannel unreachable("127.0.0.1", unreachable_port, kDialBudgetMs);
    RpcChannel reachable("127.0.0.1", server.port(), 5000);

    const ChannelClock::time_point started = ChannelClock::now();
    std::future<Expected<Buffer>> pending = unreachable.call_async(
        "Echo", "Echo", BufferView(std::string_view("nowhere")), kDialBudgetMs);
    const std::chrono::milliseconds handed_over = elapsed_since(started);
    EXPECT_LT(handed_over, std::chrono::milliseconds(500))
        << "call_async waited for the dial to finish";

    // Same thread, another channel, while the failed dial is still in the loop: this is what
    // "the caller never waits for a socket" buys a program that talks to several backends.
    const Expected<Buffer> served =
        reachable.call("Echo", "Echo", BufferView(std::string_view("here")), 5000);
    ASSERT_TRUE(served.has_value()) << static_cast<int>(served.error());
    EXPECT_EQ(text(served.value()), "here");

    // And the failed dial ends its own call instead of being waited out to the deadline.
    const Expected<Buffer> outcome = pending.get();
    ASSERT_FALSE(outcome.has_value());
    EXPECT_NE(outcome.error(), ErrorCode::OK);
    EXPECT_LT(elapsed_since(started), std::chrono::milliseconds(6000))
        << "the dial sat on the socket until its budget ran out";
    // peer_closed() is not the property to assert here: its contract is an end of file from a peer
    // this channel reached, and a dial that never reached one proves nothing about the peer. What a
    // later call finds is the connection gone, which connected() answers.
    EXPECT_FALSE(unreachable.connected());
}

// One thread carries every call a connection allows at once. The handler holds each request, so
// all of them are demonstrably in flight together rather than one after another.
TEST(ClientLoopTest, CarriesEveryInFlightCallOnOneThread) {
    EchoServer server(3);
    ASSERT_TRUE(server.ok());

    RpcChannel channel("127.0.0.1", server.port(), 10000);

    constexpr std::size_t kCalls = 64;
    static_assert(kCalls == tinyrpc::CLIENT_MAX_INFLIGHT_PER_CONNECTION,
                  "the case is about one full connection");
    std::vector<std::string> bodies;
    bodies.reserve(kCalls);
    std::vector<std::future<Expected<Buffer>>> calls;
    calls.reserve(kCalls);
    for (std::size_t index = 0; index < kCalls; ++index) {
        bodies.push_back("call-" + std::to_string(index));
        calls.push_back(
            channel.call_async("Echo", "Echo", BufferView(std::string_view(bodies.back())), 10000));
    }

    // Every submission found the previous one still in flight, and every one of them is waiting
    // on the same connection at the same time.
    EXPECT_EQ(channel.inflight_count(), kCalls);

    for (std::size_t index = 0; index < calls.size(); ++index) {
        const Expected<Buffer> answer = calls[index].get();
        ASSERT_TRUE(answer.has_value()) << index << ": " << static_cast<int>(answer.error());
        EXPECT_EQ(text(answer.value()), bodies[index]);
    }
    EXPECT_EQ(channel.inflight_count(), 0U);
    EXPECT_TRUE(channel.connected());
}

// A future nobody collects is a call nobody wants: its slot leaves the table with the future, and
// the channel stays usable, which is what a program that gives up on a call expects to find.
TEST(ClientLoopTest, LeavesNoSlotBehindWhenTheFutureIsDropped) {
    EchoServer server;
    ASSERT_TRUE(server.ok());

    RpcChannel channel("127.0.0.1", server.port(), 5000);
    {
        std::future<Expected<Buffer>> dropped =
            channel.call_async("Echo", "Echo", BufferView(std::string_view("gone")), 5000);
        EXPECT_TRUE(dropped.valid());
    }
    EXPECT_EQ(channel.inflight_count(), 0U);

    const Expected<Buffer> kept =
        channel.call("Echo", "Echo", BufferView(std::string_view("kept")), 5000);
    ASSERT_TRUE(kept.has_value()) << static_cast<int>(kept.error());
    EXPECT_EQ(text(kept.value()), "kept");
}

}  // namespace
