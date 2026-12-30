// AsyncDial: the event-loop dialer. These cases drive it the way a client will -- start from
// the loop's thread, settle from the loop's thread -- and check what comes back on the
// callback: a connected socket, the last address's refusal, or the clock running out.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "gtest/gtest.h"
#include "tinyrpc/net/async_dial.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/internal/reactor_io_driver.hpp"
#include "tinyrpc/net/socket.hpp"

namespace {

using namespace tinyrpc;
using tinyrpc::net::internal::IoDriverHolder;

constexpr auto kSettleWindow = std::chrono::seconds(10);

std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

// A loopback listener whose ephemeral port is known, so a test can dial it at once.
std::uint16_t listen_loopback(FdGuard& listener_out) {
    auto listener = create_tcp_listener("127.0.0.1", 0);
    EXPECT_TRUE(listener.has_value());
    if (!listener.has_value()) {
        return 0;
    }
    const auto port = bound_port(listener->get());
    EXPECT_TRUE(port.has_value());
    listener_out = std::move(*listener);
    return port.value_or(0);
}

std::vector<SocketAddress> one_address(std::uint16_t port) {
    auto address = make_socket_address("127.0.0.1", port);
    EXPECT_TRUE(address.has_value());
    std::vector<SocketAddress> addresses;
    if (address.has_value()) {
        addresses.push_back(*address);
    }
    return addresses;
}

// A port nothing listens on: bind it, then close it, so a connect there is refused.
std::uint16_t closed_loopback_port() {
    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    listener.reset();
    return port;
}

class AsyncDialTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        holder_ = std::make_unique<IoDriverHolder>(reactor_);
        dialer_ = std::make_unique<AsyncDial>(holder_->get());
        loop_ = std::thread([this] { (void)reactor_.run(); });
        // The id is taken from inside the loop: std::thread::get_id() can still be the
        // default id while the new thread has not begun to run, and comparing against that
        // would call a loop-side callback off-loop on a loaded machine.
        loop_thread_ = on_loop([] { return std::this_thread::get_id(); });
    }

    void TearDown() override {
        // The dialer belongs on the loop's thread: end it there, then stop the loop.
        std::atomic<bool> released{false};
        reactor_.post([this, &released] {
            dialer_.reset();
            released = true;
        });
        while (!released) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        holder_.reset();
    }

    template <typename Task>
    auto on_loop(Task task) -> decltype(task()) {
        using Result = decltype(task());
        std::promise<Result> promise;
        auto future = promise.get_future();
        reactor_.post([&promise, task]() mutable { promise.set_value(task()); });
        return future.get();
    }

    Expected<AsyncDial::DialId> start_quietly(std::vector<SocketAddress> addresses,
                                              std::uint64_t deadline_ms,
                                              AsyncDial::Callback on_done) {
        return on_loop([this, addresses = std::move(addresses), deadline_ms,
                        on_done = std::move(on_done)]() mutable -> Expected<AsyncDial::DialId> {
            return dialer_->start(std::move(addresses), deadline_ms, std::move(on_done));
        });
    }

    AsyncDial::DialId start_dial(std::vector<SocketAddress> addresses, std::uint64_t deadline_ms,
                                 AsyncDial::Callback on_done) {
        Expected<AsyncDial::DialId> started =
            start_quietly(std::move(addresses), deadline_ms, std::move(on_done));
        EXPECT_TRUE(started.has_value());
        return started.value_or(0);
    }

    std::size_t pending() {
        return on_loop([this] { return dialer_->pending(); });
    }

    bool cancel(AsyncDial::DialId id) {
        return on_loop([this, id] { return dialer_->cancel(id); });
    }

    std::size_t expire(std::uint64_t now) {
        return on_loop([this, now] { return dialer_->expire(now); });
    }

    tinyrpc::DefaultReactor reactor_;
    std::unique_ptr<IoDriverHolder> holder_;
    std::unique_ptr<AsyncDial> dialer_;
    std::thread loop_;
    std::thread::id loop_thread_;
};

// The happy path: a listener on loopback answers, and what comes back is a socket that is
// connected, tuned the way connect_tcp() tunes one, and nothing else.
TEST_F(AsyncDialTest, ADialToAListenerHandsBackAConnectedSocket) {
    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    ASSERT_NE(port, 0);

    auto promise = std::make_shared<std::promise<AsyncDial::Outcome>>();
    auto future = promise->get_future();
    std::atomic<bool> ran_on_loop{false};

    start_dial(one_address(port), now_ms() + 5000,
               [promise, this, &ran_on_loop](AsyncDial::DialId, AsyncDial::Outcome outcome) {
                   ran_on_loop = std::this_thread::get_id() == loop_thread_;
                   promise->set_value(std::move(outcome));
               });

    ASSERT_EQ(future.wait_for(kSettleWindow), std::future_status::ready);
    const AsyncDial::Outcome outcome = future.get();
    ASSERT_TRUE(outcome.socket.valid());
    EXPECT_EQ(outcome.error, ErrorCode::OK);
    EXPECT_EQ(outcome.socket_error, 0);
    EXPECT_EQ(outcome.attempts, 1U);
    EXPECT_TRUE(ran_on_loop.load());

    const Expected<int> nodelay = socket_option(outcome.socket.get(), IPPROTO_TCP, TCP_NODELAY);
    ASSERT_TRUE(nodelay.has_value());
    // The property is "Nagle is off", which the platforms report as any non-zero value; the
    // integer spelling of "on" is not the same everywhere.
    EXPECT_NE(nodelay.value(), 0);

    // The connection is real: the listener accepts it.
    const Expected<FdGuard> accepted = accept_socket(listener.get());
    ASSERT_TRUE(accepted.has_value());
    EXPECT_EQ(pending(), 0U);
}

// A refusal is reported, not waited out. The platform error travels with it so an HTTP client
// can still tell refused from unreachable.
TEST_F(AsyncDialTest, ARefusedAddressReportsThePlatformErrorAndNoSocket) {
    const std::uint16_t port = closed_loopback_port();
    ASSERT_NE(port, 0);

    auto promise = std::make_shared<std::promise<AsyncDial::Outcome>>();
    auto future = promise->get_future();
    start_dial(one_address(port), now_ms() + 8000,
               [promise](AsyncDial::DialId, AsyncDial::Outcome outcome) {
                   promise->set_value(std::move(outcome));
               });

    ASSERT_EQ(future.wait_for(kSettleWindow), std::future_status::ready);
    const AsyncDial::Outcome outcome = future.get();
    EXPECT_FALSE(outcome.socket.valid());
    EXPECT_EQ(outcome.error, ErrorCode::SOCKET_IO_ERROR);
    EXPECT_EQ(outcome.attempts, 1U);
#if !defined(TINYRPC_IO_IOCP)
    // A readiness backend learns the refusal from a socket call, so it carries the platform's
    // own number. A completion backend only sees the completion status; see async_dial.hpp.
    EXPECT_NE(outcome.socket_error, 0);
#endif
    EXPECT_EQ(pending(), 0U);
}

// Addresses are tried in order, one at a time; the last answer is the one that counts.
TEST_F(AsyncDialTest, TheFirstRefusalMovesOnToTheNextAddress) {
    FdGuard listener;
    const std::uint16_t live = listen_loopback(listener);
    ASSERT_NE(live, 0);
    const std::uint16_t dead = closed_loopback_port();
    ASSERT_NE(dead, 0);

    std::vector<SocketAddress> addresses = one_address(dead);
    const std::vector<SocketAddress> second = one_address(live);
    addresses.insert(addresses.end(), second.begin(), second.end());

    auto promise = std::make_shared<std::promise<AsyncDial::Outcome>>();
    auto future = promise->get_future();
    start_dial(std::move(addresses), now_ms() + 8000,
               [promise](AsyncDial::DialId, AsyncDial::Outcome outcome) {
                   promise->set_value(std::move(outcome));
               });

    ASSERT_EQ(future.wait_for(kSettleWindow), std::future_status::ready);
    const AsyncDial::Outcome outcome = future.get();
    ASSERT_TRUE(outcome.socket.valid());
    EXPECT_EQ(outcome.error, ErrorCode::OK);
    EXPECT_EQ(outcome.attempts, 2U);

    const Expected<FdGuard> accepted = accept_socket(listener.get());
    ASSERT_TRUE(accepted.has_value());
}

// The clock is the owner's: expire() is what a deadline tick calls, and a dial past its
// deadline ends as CONNECTION_TIMEOUT without its address ever answering.
TEST_F(AsyncDialTest, ExpiringPastTheDeadlineEndsTheDialAsATimeout) {
    auto address = make_socket_address("10.255.255.1", 9);
    ASSERT_TRUE(address.has_value());

    auto promise = std::make_shared<std::promise<AsyncDial::Outcome>>();
    auto future = promise->get_future();
    const std::uint64_t deadline = now_ms() + 60;
    start_dial({*address}, deadline, [promise](AsyncDial::DialId, AsyncDial::Outcome outcome) {
        promise->set_value(std::move(outcome));
    });

    // Past the deadline, whatever the address did in the meantime.
    EXPECT_EQ(expire(deadline + 1000), 1U);

    ASSERT_EQ(future.wait_for(kSettleWindow), std::future_status::ready);
    const AsyncDial::Outcome outcome = future.get();
    EXPECT_FALSE(outcome.socket.valid());
    EXPECT_EQ(outcome.error, ErrorCode::CONNECTION_TIMEOUT);
    EXPECT_EQ(pending(), 0U);

    // Nothing is left to expire a second time.
    EXPECT_EQ(expire(deadline + 2000), 0U);
}

// cancel() ends a dial without calling back: the caller cancelled, so it already knows.
TEST_F(AsyncDialTest, CancellingADialReturnsNoCallback) {
    auto address = make_socket_address("10.255.255.1", 9);
    ASSERT_TRUE(address.has_value());

    std::atomic<bool> called{false};
    const AsyncDial::DialId id =
        start_dial({*address}, now_ms() + 30000,
                   [&called](AsyncDial::DialId, AsyncDial::Outcome) { called = true; });
    EXPECT_EQ(pending(), 1U);

    EXPECT_TRUE(cancel(id));
    EXPECT_EQ(pending(), 0U);
    EXPECT_FALSE(cancel(id));

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_FALSE(called.load());
    EXPECT_EQ(expire(now_ms() + 60000), 0U);
}

// Nothing to dial or nowhere to answer is refused before anything starts.
TEST_F(AsyncDialTest, EmptyAddressListAndEmptyCallbackAreInvalidArguments) {
    const Expected<AsyncDial::DialId> no_addresses =
        start_quietly({}, now_ms() + 1000, [](AsyncDial::DialId, AsyncDial::Outcome) {});
    EXPECT_FALSE(no_addresses.has_value());
    EXPECT_EQ(no_addresses.error(), ErrorCode::INVALID_ARGUMENT);

    const Expected<AsyncDial::DialId> no_callback =
        start_quietly(one_address(closed_loopback_port()), now_ms() + 1000, nullptr);
    EXPECT_FALSE(no_callback.has_value());
    EXPECT_EQ(no_callback.error(), ErrorCode::INVALID_ARGUMENT);

    EXPECT_EQ(pending(), 0U);
}

// One dialer carries many dials on one loop thread: no per-dial thread, no per-dial wakeup, and
// every callback lands on that thread.
TEST_F(AsyncDialTest, ManyDialsShareOneLoopAndAllSettleOnItsThread) {
    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    ASSERT_NE(port, 0);

    constexpr std::size_t kDials = 16;
    std::atomic<std::size_t> settled{0};
    std::atomic<std::size_t> off_loop{0};
    std::mutex guard;
    std::vector<AsyncDial::Outcome> outcomes;

    auto all_done = std::make_shared<std::promise<void>>();
    auto all_done_future = all_done->get_future();

    for (std::size_t index = 0; index < kDials; ++index) {
        start_dial(one_address(port), now_ms() + 8000,
                   [&, all_done](AsyncDial::DialId, AsyncDial::Outcome outcome) {
                       if (std::this_thread::get_id() != loop_thread_) {
                           off_loop.fetch_add(1);
                       }
                       {
                           std::lock_guard<std::mutex> lock(guard);
                           outcomes.push_back(std::move(outcome));
                       }
                       if (settled.fetch_add(1) + 1 == kDials) {
                           all_done->set_value();
                       }
                   });
    }

    ASSERT_EQ(all_done_future.wait_for(kSettleWindow), std::future_status::ready);
    EXPECT_EQ(off_loop.load(), 0U);
    {
        std::lock_guard<std::mutex> lock(guard);
        ASSERT_EQ(outcomes.size(), kDials);
        for (const AsyncDial::Outcome& outcome : outcomes) {
            EXPECT_TRUE(outcome.socket.valid());
            EXPECT_EQ(outcome.error, ErrorCode::OK);
        }
    }
    EXPECT_EQ(pending(), 0U);

    for (std::size_t index = 0; index < kDials; ++index) {
        const Expected<FdGuard> accepted = accept_socket(listener.get());
        ASSERT_TRUE(accepted.has_value()) << "accepted " << index;
    }
}

}  // namespace
