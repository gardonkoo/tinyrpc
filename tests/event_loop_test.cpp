#include <future>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/net/internal/default_event_loop.hpp"
#include "tinyrpc/net/internal/event_loop.hpp"
#include "tinyrpc/net/internal/io_backend.hpp"

namespace {

using ::tinyrpc::net::internal::EventLoop;
using ::tinyrpc::net::internal::INVALID_TIMER_ID;
using ::tinyrpc::net::internal::IoBackend;
using ::tinyrpc::net::internal::TimerId;

class RunningLoop {
public:
    explicit RunningLoop(::tinyrpc::net::internal::EventLoop& loop)
        : loop_(loop), thread_([&loop] { (void)loop.run(); }) {}

    ~RunningLoop() { stop_and_join(); }

    RunningLoop(const RunningLoop&) = delete;
    RunningLoop& operator=(const RunningLoop&) = delete;

    void stop_and_join() {
        loop_.stop();
        if (thread_.joinable()) {
            thread_.join();
        }
    }

private:
    ::tinyrpc::net::internal::EventLoop& loop_;
    std::thread thread_;
};

TEST(EventLoopTest, DefaultBackendMatchesPlatform) {
#if defined(TINYRPC_IO_IOCP)
    EXPECT_EQ(::tinyrpc::net::internal::default_io_backend(),
              ::tinyrpc::net::internal::IoBackend::Iocp);
#elif defined(TINYRPC_REACTOR_WINPOLL)
    EXPECT_EQ(::tinyrpc::net::internal::default_io_backend(),
              ::tinyrpc::net::internal::IoBackend::WinPoll);
#elif defined(TINYRPC_REACTOR_EPOLL)
    EXPECT_EQ(::tinyrpc::net::internal::default_io_backend(),
              ::tinyrpc::net::internal::IoBackend::Epoll);
#elif defined(TINYRPC_REACTOR_KQUEUE)
    EXPECT_EQ(::tinyrpc::net::internal::default_io_backend(),
              ::tinyrpc::net::internal::IoBackend::Kqueue);
#else
    EXPECT_EQ(::tinyrpc::net::internal::default_io_backend(),
              ::tinyrpc::net::internal::IoBackend::Poll);
#endif
}

// Every backend value must report its own CMake name: the name is what shows up in
// logs and in the "-DTINYRPC_IO_BACKEND=" round trip, so a missing case silently
// turns a diagnostic into "unknown". This runs in every build, unlike the platform
// expectation above.
TEST(EventLoopTest, EveryBackendHasItsOwnName) {
    EXPECT_STREQ(::tinyrpc::net::internal::io_backend_name(IoBackend::Epoll), "epoll");
    EXPECT_STREQ(::tinyrpc::net::internal::io_backend_name(IoBackend::Kqueue), "kqueue");
    EXPECT_STREQ(::tinyrpc::net::internal::io_backend_name(IoBackend::Poll), "poll");
    EXPECT_STREQ(::tinyrpc::net::internal::io_backend_name(IoBackend::WinPoll), "winpoll");
    EXPECT_STREQ(::tinyrpc::net::internal::io_backend_name(IoBackend::Iocp), "iocp");
}

TEST(EventLoopTest, OpensIdempotentlyAndRejectsInvalidRequests) {
    auto loop = ::tinyrpc::net::internal::make_default_event_loop();
    ASSERT_NE(loop, nullptr);
    EXPECT_EQ(loop->run().error(), tinyrpc::ErrorCode::INVALID_ARGUMENT);
    ASSERT_TRUE(loop->open().has_value());
    EXPECT_TRUE(loop->open().has_value());
    EXPECT_EQ(loop->schedule_after(std::chrono::milliseconds(0), [] {}),
              ::tinyrpc::net::internal::INVALID_TIMER_ID);
    EXPECT_EQ(loop->schedule_after(std::chrono::milliseconds(1), {}),
              ::tinyrpc::net::internal::INVALID_TIMER_ID);
    loop->cancel_timer(::tinyrpc::net::internal::INVALID_TIMER_ID);
    loop->cancel_timer(12345);
}

TEST(EventLoopTest, PostExecutesOnTheLoopThread) {
    auto loop = ::tinyrpc::net::internal::make_default_event_loop();
    ASSERT_TRUE(loop->open().has_value());

    std::promise<bool> done;
    auto future = done.get_future();
    const std::thread::id caller = std::this_thread::get_id();

    RunningLoop runner(*loop);
    loop->post([&done, caller] { done.set_value(std::this_thread::get_id() != caller); });

    const auto status = future.wait_for(std::chrono::seconds(3));
    runner.stop_and_join();
    ASSERT_EQ(status, std::future_status::ready);
    EXPECT_TRUE(future.get());
    EXPECT_FALSE(loop->running());
}

TEST(EventLoopTest, StopWakesABlockedLoop) {
    auto loop = ::tinyrpc::net::internal::make_default_event_loop();
    ASSERT_TRUE(loop->open().has_value());

    std::promise<void> entered;
    auto future = entered.get_future();
    std::thread thread([&loop] { (void)loop->run(); });
    loop->post([&entered] { entered.set_value(); });

    const auto status = future.wait_for(std::chrono::seconds(3));
    loop->stop();
    thread.join();
    ASSERT_EQ(status, std::future_status::ready);
    EXPECT_FALSE(loop->running());
}

TEST(EventLoopTest, TimersFireInDeadlineOrderAndCancelledTimerDoesNotRun) {
    auto loop = ::tinyrpc::net::internal::make_default_event_loop();
    ASSERT_TRUE(loop->open().has_value());

    const std::thread::id loop_thread = std::this_thread::get_id();
    std::vector<int> fired;
    bool same_thread = false;

    const ::tinyrpc::net::internal::TimerId second =
        loop->schedule_after(std::chrono::milliseconds(250), [&fired] { fired.push_back(2); });
    const ::tinyrpc::net::internal::TimerId first =
        loop->schedule_after(std::chrono::milliseconds(20), [&fired, &same_thread, loop_thread] {
            fired.push_back(1);
            same_thread = std::this_thread::get_id() == loop_thread;
        });
    const ::tinyrpc::net::internal::TimerId cancelled =
        loop->schedule_after(std::chrono::milliseconds(120), [&fired] { fired.push_back(99); });
    ASSERT_NE(first, ::tinyrpc::net::internal::INVALID_TIMER_ID);
    ASSERT_NE(second, ::tinyrpc::net::internal::INVALID_TIMER_ID);
    ASSERT_NE(cancelled, ::tinyrpc::net::internal::INVALID_TIMER_ID);
    loop->cancel_timer(cancelled);

    const ::tinyrpc::net::internal::TimerId stopper =
        loop->schedule_after(std::chrono::milliseconds(400), [&loop] { loop->stop(); });
    ASSERT_NE(stopper, ::tinyrpc::net::internal::INVALID_TIMER_ID);

    ASSERT_TRUE(loop->run().has_value());
    EXPECT_FALSE(loop->running());
    EXPECT_EQ(fired, (std::vector<int>{1, 2}));
    EXPECT_TRUE(same_thread);
}

TEST(EventLoopTest, TimerCanCancelItselfFromItsCallback) {
    auto loop = ::tinyrpc::net::internal::make_default_event_loop();
    ASSERT_TRUE(loop->open().has_value());

    ::tinyrpc::net::internal::TimerId id = ::tinyrpc::net::internal::INVALID_TIMER_ID;
    int fired = 0;
    id = loop->schedule_after(std::chrono::milliseconds(20), [&loop, &id, &fired] {
        ++fired;
        loop->cancel_timer(id);
        loop->stop();
    });
    ASSERT_NE(id, ::tinyrpc::net::internal::INVALID_TIMER_ID);
    ASSERT_TRUE(loop->run().has_value());
    EXPECT_EQ(fired, 1);
}

}  // namespace