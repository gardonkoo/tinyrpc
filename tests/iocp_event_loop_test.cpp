#include <gtest/gtest.h>

#include "tinyrpc/net/internal/io_backend.hpp"

#if defined(TINYRPC_IO_IOCP)

#include <chrono>
#include <cstdint>
#include <future>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "tinyrpc/net/internal/winsock_headers.hpp"

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/net/internal/iocp_driver.hpp"
#include "tinyrpc/net/internal/iocp_event_loop.hpp"
#include "tinyrpc/net/internal/winsock.hpp"
#include "tinyrpc/net/socket_handle.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::SocketHandle;
using ::tinyrpc::net::internal::IocpCompletionDriver;
using ::tinyrpc::net::internal::IocpEventLoop;
using ::tinyrpc::net::internal::IoRequest;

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

TEST(IocpEventLoopTest, OpensIdempotentlyAndRejectsInvalidRequests) {
    EXPECT_EQ(::tinyrpc::net::internal::default_io_backend(),
              ::tinyrpc::net::internal::IoBackend::Iocp);

    ::tinyrpc::net::internal::IocpEventLoop loop;
    EXPECT_EQ(loop.run().error(), ErrorCode::INVALID_ARGUMENT);
    ASSERT_TRUE(loop.open().has_value());
    ASSERT_NE(loop.native_handle(), nullptr);
    EXPECT_TRUE(loop.open().has_value());
    EXPECT_EQ(loop.schedule_after(std::chrono::milliseconds(0), [] {}),
              ::tinyrpc::net::internal::INVALID_TIMER_ID);
    EXPECT_EQ(loop.schedule_after(std::chrono::milliseconds(1), {}),
              ::tinyrpc::net::internal::INVALID_TIMER_ID);
    loop.cancel_timer(::tinyrpc::net::internal::INVALID_TIMER_ID);
    loop.cancel_timer(12345);
}

TEST(IocpEventLoopTest, PostRunsOnLoopThreadAndStopWakes) {
    ::tinyrpc::net::internal::IocpEventLoop loop;
    ASSERT_TRUE(loop.open().has_value());

    std::promise<bool> done;
    auto future = done.get_future();
    const std::thread::id caller = std::this_thread::get_id();

    RunningLoop runner(loop);
    loop.post([&done, caller] { done.set_value(std::this_thread::get_id() != caller); });

    ASSERT_EQ(future.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    runner.stop_and_join();
    EXPECT_TRUE(future.get());
    EXPECT_FALSE(loop.running());
}

TEST(IocpEventLoopTest, TimersFireInOrderAndCanBeCancelled) {
    ::tinyrpc::net::internal::IocpEventLoop loop;
    ASSERT_TRUE(loop.open().has_value());

    std::vector<int> fired;
    const std::thread::id loop_thread = std::this_thread::get_id();
    bool same_thread = false;

    const auto second =
        loop.schedule_after(std::chrono::milliseconds(250), [&fired] { fired.push_back(2); });
    const auto first =
        loop.schedule_after(std::chrono::milliseconds(20), [&fired, &same_thread, loop_thread] {
            fired.push_back(1);
            same_thread = std::this_thread::get_id() == loop_thread;
        });
    const auto cancelled =
        loop.schedule_after(std::chrono::milliseconds(120), [&fired] { fired.push_back(99); });
    ASSERT_NE(first, ::tinyrpc::net::internal::INVALID_TIMER_ID);
    ASSERT_NE(second, ::tinyrpc::net::internal::INVALID_TIMER_ID);
    ASSERT_NE(cancelled, ::tinyrpc::net::internal::INVALID_TIMER_ID);
    loop.cancel_timer(cancelled);

    const auto stopper =
        loop.schedule_after(std::chrono::milliseconds(400), [&loop] { loop.stop(); });
    ASSERT_NE(stopper, ::tinyrpc::net::internal::INVALID_TIMER_ID);

    ASSERT_TRUE(loop.run().has_value());
    EXPECT_FALSE(loop.running());
    EXPECT_EQ(fired, (std::vector<int>{1, 2}));
    EXPECT_TRUE(same_thread);
}

TEST(IocpDriverTest, RejectsInvalidStarts) {
    ::tinyrpc::net::internal::IocpEventLoop loop;
    ASSERT_TRUE(loop.open().has_value());
    ::tinyrpc::net::internal::IocpCompletionDriver driver(loop);

    SocketHandle invalid;
    ::tinyrpc::net::internal::IoRequest request;
    EXPECT_EQ(driver.attach(invalid).error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(driver.start_read(invalid, nullptr, 0, request).error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(driver.start_write(invalid, nullptr, 0, request).error(),
              ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(driver.start_connect(invalid, nullptr, 0, request).error(),
              ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(driver.start_accept(invalid, invalid, nullptr, 0, request).error(),
              ErrorCode::INVALID_ARGUMENT);
    EXPECT_FALSE(request.pending());
}

TEST(IocpDriverTest, ReadsAndWritesLoopbackSocketsThroughCompletionPort) {
    ASSERT_TRUE(::tinyrpc::net::internal::ensure_winsock().has_value());

    ::tinyrpc::net::internal::IocpEventLoop loop;
    ASSERT_TRUE(loop.open().has_value());
    ::tinyrpc::net::internal::IocpCompletionDriver driver(loop);

    const SOCKET listener_raw =
        ::WSASocket(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED);
    ASSERT_NE(listener_raw, INVALID_SOCKET);
    SocketHandle listener(listener_raw);

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    ASSERT_EQ(::bind(listener.get(), reinterpret_cast<const sockaddr*>(&address),
                     static_cast<int>(sizeof(address))),
              0);

    sockaddr_in bound{};
    int bound_length = static_cast<int>(sizeof(bound));
    ASSERT_EQ(::getsockname(listener.get(), reinterpret_cast<sockaddr*>(&bound), &bound_length), 0);
    ASSERT_EQ(::listen(listener.get(), 1), 0);

    const SOCKET client_raw =
        ::WSASocket(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED);
    ASSERT_NE(client_raw, INVALID_SOCKET);
    SocketHandle client(client_raw);
    ASSERT_EQ(::connect(client.get(), reinterpret_cast<const sockaddr*>(&bound),
                        static_cast<int>(sizeof(bound))),
              0);

    const SOCKET accepted_raw = ::accept(listener.get(), nullptr, nullptr);
    ASSERT_NE(accepted_raw, INVALID_SOCKET);
    SocketHandle accepted(accepted_raw);

    ASSERT_TRUE(driver.attach(client, 11).has_value());
    ASSERT_TRUE(driver.attach(accepted, 12).has_value());

    const std::string payload = "hello";
    std::string received(payload.size(), '\0');

    std::promise<std::pair<std::uint32_t, ErrorCode>> write_done;
    std::promise<std::pair<std::uint32_t, ErrorCode>> read_done;
    ::tinyrpc::net::internal::IoRequest write_request(
        [&write_done](std::uint32_t bytes, ErrorCode error) {
            write_done.set_value({bytes, error});
        });
    ::tinyrpc::net::internal::IoRequest read_request(
        [&read_done](std::uint32_t bytes, ErrorCode error) {
            read_done.set_value({bytes, error});
        });

    ASSERT_TRUE(
        driver.start_read(accepted, &received[0], received.size(), read_request).has_value());
    ASSERT_TRUE(
        driver.start_write(client, payload.data(), payload.size(), write_request).has_value());

    auto write_future = write_done.get_future();
    auto read_future = read_done.get_future();
    RunningLoop runner(loop);

    const bool ready =
        write_future.wait_for(std::chrono::seconds(5)) == std::future_status::ready &&
        read_future.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    runner.stop_and_join();
    ASSERT_TRUE(ready);

    const auto write_result = write_future.get();
    const auto read_result = read_future.get();
    EXPECT_EQ(write_result.first, payload.size());
    EXPECT_EQ(write_result.second, ErrorCode::OK);
    EXPECT_EQ(read_result.first, payload.size());
    EXPECT_EQ(read_result.second, ErrorCode::OK);
    EXPECT_EQ(received, payload);
    EXPECT_TRUE(write_request.completed());
    EXPECT_TRUE(read_request.completed());
    EXPECT_FALSE(write_request.pending());
    EXPECT_FALSE(read_request.pending());
}

}  // namespace

#else

namespace {

TEST(IocpEventLoopTest, BackendIsNotSelectedOnPosix) {
    EXPECT_NE(::tinyrpc::net::internal::default_io_backend(),
              ::tinyrpc::net::internal::IoBackend::Iocp);
}

}  // namespace

#endif