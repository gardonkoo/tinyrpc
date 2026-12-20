
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "test_socket_compat.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/internal/periodic_timer.hpp"
#include "tinyrpc/net/internal/reactor_io_driver.hpp"
#include "tinyrpc/net/internal/socket_error.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/transport.hpp"
#if defined(TINYRPC_IO_POSIX)
#include "tinyrpc/net/internal/wakeup.hpp"
#endif
#include "tinyrpc/util/fd_guard.hpp"

namespace {

using tinyrpc::DefaultReactor;
using tinyrpc::EventHandler;
using tinyrpc::EventMask;
using tinyrpc::FdGuard;
#if defined(TINYRPC_IO_POSIX)
using ::tinyrpc::net::internal::Wakeup;
#endif

// Portable readiness wait: the compat layer maps it onto poll() or WSAPoll and the
// socket helpers know which error vocabulary reports EINTR.
bool wait_readable(tinyrpc::NativeSocket fd, int timeout_ms) {
    tinyrpc::test::PollFd item{};
    item.fd = fd;
    item.events = POLLIN;
    for (;;) {
        const int ready = tinyrpc::test::poll(&item, 1, timeout_ms);
        if (ready < 0 &&
            tinyrpc::socket_error_interrupted(::tinyrpc::net::internal::last_socket_error())) {
            continue;
        }
        return ready > 0 && (item.revents & POLLIN) != 0;
    }
}

// View of the accepted socket handed to IoDriver: the readiness backend really
// calls read/write here, while the completion backend keys off fd().
class SocketTransport final : public tinyrpc::Transport {
public:
    explicit SocketTransport(tinyrpc::NativeSocket fd) noexcept : fd_(fd) {}

    tinyrpc::NativeSocket fd() const noexcept override { return fd_; }

    std::ptrdiff_t read(tinyrpc::MutableBufferView destination) override {
#if defined(TINYRPC_IO_WINSOCK)
        const int received = ::recv(fd_, reinterpret_cast<char*>(destination.data()),
                                    static_cast<int>(destination.size()), 0);
        return static_cast<std::ptrdiff_t>(received);
#else
        return ::recv(fd_, destination.data(), destination.size(), 0);
#endif
    }

    std::ptrdiff_t write(tinyrpc::BufferView source) override {
#if defined(TINYRPC_IO_WINSOCK)
        const int sent = ::send(fd_, reinterpret_cast<const char*>(source.data()),
                                static_cast<int>(source.size()), tinyrpc::SEND_NO_SIGNAL_FLAGS);
        return static_cast<std::ptrdiff_t>(sent);
#else
        return ::send(fd_, source.data(), source.size(), tinyrpc::SEND_NO_SIGNAL_FLAGS);
#endif
    }

private:
    tinyrpc::NativeSocket fd_;
};

// Echoes everything it reads back to the peer; used to exercise the reactor's
// edge-triggered delivery and the IoDriver seam on both readiness and completion
// backends.
class EchoConnection : public EventHandler {
public:
    EchoConnection(DefaultReactor& reactor, FdGuard socket)
        : reactor_(reactor),
          socket_(std::move(socket)),
          driver_(reactor),
          transport_(socket_.get()) {}

    ~EchoConnection() override { (void)reactor_.remove(socket_.get()); }

    bool handle_read() override {
        std::uint8_t buffer[tinyrpc::CONNECTION_READ_BUFFER_SIZE];
        for (;;) {
            const tinyrpc::IoResult received =
                driver_.get().read(transport_, tinyrpc::MutableBufferView(buffer, sizeof(buffer)));
            if (received.interrupted()) {
                continue;
            }
            if (received.would_block()) {
                return true;
            }
            if (!received.ok() || received.bytes <= 0) {
                return false;
            }
            std::size_t offset = 0;
            const std::size_t count = static_cast<std::size_t>(received.bytes);
            while (offset < count) {
                const tinyrpc::IoResult sent = driver_.get().write(
                    transport_, tinyrpc::BufferView(buffer + offset, count - offset));
                if (sent.interrupted()) {
                    continue;
                }
                if (sent.would_block()) {
                    return true;
                }
                if (!sent.ok() || sent.bytes <= 0) {
                    return false;
                }
                offset += static_cast<std::size_t>(sent.bytes);
            }
            return true;
        }
    }

    bool handle_write() override { return true; }

    void handle_error() override {}

    tinyrpc::NativeSocket fd() const override { return socket_.get(); }

private:
    DefaultReactor& reactor_;
    FdGuard socket_;
    ::tinyrpc::net::internal::IoDriverHolder driver_;
    SocketTransport transport_;
};

class EchoServer : public EventHandler {
public:
    EchoServer(DefaultReactor& reactor, FdGuard listener)
        : reactor_(reactor), listener_(std::move(listener)), driver_(reactor) {}

    bool handle_read() override {
        for (;;) {
            FdGuard connection;
            const tinyrpc::IoResult accepted = driver_.get().accept(listener_.get(), connection);
            if (!accepted.ok() || !connection.valid()) {
                if (accepted.would_block()) {
                    return true;
                }
                return accepted.interrupted();
            }
            auto handler = std::make_unique<EchoConnection>(reactor_, std::move(connection));
            if (!reactor_
                     .add(handler->fd(), handler.get(),
                          EventMask::READABLE | EventMask::WRITABLE | EventMask::EDGE)
                     .has_value()) {
                delete handler.release();
                continue;
            }
            connections_.push_back(std::move(handler));
        }
    }

    bool handle_write() override { return true; }

    void handle_error() override {}

    tinyrpc::NativeSocket fd() const override { return listener_.get(); }

    std::size_t connection_count() const { return connections_.size(); }

private:
    DefaultReactor& reactor_;
    FdGuard listener_;
    ::tinyrpc::net::internal::IoDriverHolder driver_;
    std::vector<std::unique_ptr<EchoConnection>> connections_;
};

#if defined(TINYRPC_IO_POSIX)
TEST(WakeupTest, NotifyDrainsOnce) {
    ::tinyrpc::net::internal::Wakeup wakeup;
    EXPECT_FALSE(wakeup.valid());
    EXPECT_FALSE(wakeup.drain());
    wakeup.notify();  // no descriptor yet: a no-op
    ASSERT_TRUE(wakeup.open());
    EXPECT_TRUE(wakeup.open());  // idempotent
    EXPECT_TRUE(wakeup.valid());
    EXPECT_GE(wakeup.fd(), 0);
    EXPECT_FALSE(wakeup.drain());
    wakeup.notify();
    wakeup.notify();
    EXPECT_TRUE(wakeup.drain());
    EXPECT_FALSE(wakeup.drain());
    wakeup.reset();
    EXPECT_FALSE(wakeup.valid());
}
#endif

TEST(ReactorTest, OpensDescriptors) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    EXPECT_TRUE(reactor.is_open());
#if defined(TINYRPC_REACTOR_EPOLL)
    EXPECT_GE(reactor.epoll_fd(), 0);
#endif
    EXPECT_TRUE(reactor.open().has_value());  // idempotent
}

TEST(ReactorTest, RejectsInvalidHandler) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    const auto result = reactor.add(-1, nullptr);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), tinyrpc::ErrorCode::INVALID_ARGUMENT);
}

TEST(ReactorTest, StopWakesBlockedLoop) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    std::atomic<bool> finished{false};
    std::thread loop([&reactor, &finished] {
        (void)reactor.run();
        finished.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    reactor.stop();
    loop.join();
    EXPECT_TRUE(finished.load(std::memory_order_acquire));
    EXPECT_FALSE(reactor.running());
}

TEST(ReactorTest, EchoRoundTripOverLoopback) {
    auto listener = tinyrpc::create_tcp_listener("127.0.0.1", 0);
    ASSERT_TRUE(listener.has_value());
    const auto port = tinyrpc::bound_port(listener->get());
    ASSERT_TRUE(port.has_value());
    ASSERT_NE(port.value(), 0);

    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    EchoServer server(reactor, std::move(*listener));
    ASSERT_TRUE(
        reactor.add(server.fd(), &server, EventMask::READABLE | EventMask::EDGE).has_value());

    std::thread loop([&reactor] { (void)reactor.run(); });

    auto client = tinyrpc::connect_tcp("127.0.0.1", port.value());
    ASSERT_TRUE(client.has_value());

    const char* first = "hello";
    ASSERT_EQ(tinyrpc::test::send_bytes(client->get(), first, 5, tinyrpc::SEND_NO_SIGNAL_FLAGS), 5);

    std::uint8_t reply[64] = {};
    std::size_t received = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (received < 5 && std::chrono::steady_clock::now() < deadline) {
        const ssize_t count =
            tinyrpc::test::recv_bytes(client->get(), reply + received, 5 - received, 0);
        if (count > 0) {
            received += static_cast<std::size_t>(count);
            continue;
        }
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        break;
    }
    ASSERT_EQ(received, 5U);
    EXPECT_EQ(std::string(reinterpret_cast<char*>(reply), received), "hello");

    const char* second = "world";
    ASSERT_EQ(tinyrpc::test::send_bytes(client->get(), second, 5, tinyrpc::SEND_NO_SIGNAL_FLAGS),
              5);
    received = 0;
    while (received < 5 && std::chrono::steady_clock::now() < deadline) {
        const ssize_t count =
            tinyrpc::test::recv_bytes(client->get(), reply + received, 5 - received, 0);
        if (count > 0) {
            received += static_cast<std::size_t>(count);
            continue;
        }
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        break;
    }
    ASSERT_EQ(received, 5U);
    EXPECT_EQ(std::string(reinterpret_cast<char*>(reply), received), "world");

    client->reset();
    reactor.stop();
    loop.join();

#if !defined(TINYRPC_IO_IOCP)
    EXPECT_GE(reactor.dispatched_event_count(), 2U);
#endif
    EXPECT_EQ(server.connection_count(), 1U);
}

TEST(ReactorTest, RejectsInvalidModify) {
    DefaultReactor reactor;
    EXPECT_FALSE(reactor.modify(-1, EventMask::READABLE).has_value());
    ASSERT_TRUE(reactor.open().has_value());
    const auto result = reactor.modify(-1, EventMask::READABLE | EventMask::EDGE);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), tinyrpc::ErrorCode::INVALID_ARGUMENT);
}

// Keeps only the hang-up bit, the way a suspended reader does: the peer going
// away must still wake the handler even without READABLE.
class CloseWatcher : public EventHandler {
public:
    explicit CloseWatcher(tinyrpc::NativeSocket fd) : fd_(fd) {}

    bool handle_read() override {
        reads.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    bool handle_write() override { return true; }

    void handle_error() override { errors.fetch_add(1, std::memory_order_relaxed); }

    tinyrpc::NativeSocket fd() const override { return fd_; }

    std::atomic<int> reads{0};
    std::atomic<int> errors{0};

private:
    tinyrpc::NativeSocket fd_;
};

TEST(ReactorTest, HangupBitReportsPeerClose) {
    // A TCP pair, not a unix socketpair: epoll reports a closed unix peer as
    // EPOLLHUP (the error path), while EPOLLRDHUP -- what HANGUP maps to -- is a
    // TCP half-close notification.
    auto listener = tinyrpc::create_tcp_listener("127.0.0.1", 0);
    ASSERT_TRUE(listener.has_value());
    const auto port = tinyrpc::bound_port(listener->get());
    ASSERT_TRUE(port.has_value());
    auto client = tinyrpc::connect_tcp("127.0.0.1", port.value());
    ASSERT_TRUE(client.has_value());
    // The listener is non-blocking: wait for it to report a completed connection
    // before accepting it, rather than sleeping and retrying a syscall.
    ASSERT_TRUE(wait_readable(listener->get(), 3000));
    auto accepted = tinyrpc::accept_connection(listener->get());
    ASSERT_TRUE(accepted.has_value());

    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    CloseWatcher watcher(client->get());
    ASSERT_TRUE(
        reactor.add(client->get(), &watcher, EventMask::EDGE | EventMask::HANGUP).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    accepted->reset();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while ((watcher.reads.load(std::memory_order_relaxed) +
            watcher.errors.load(std::memory_order_relaxed)) == 0 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    reactor.stop();
    loop.join();

    EXPECT_EQ(watcher.reads.load(std::memory_order_relaxed), 1);
    EXPECT_EQ(watcher.errors.load(std::memory_order_relaxed), 0);
}

// Posting from another thread is the path that has to wake a parked loop, and each
// backend implements the wake differently: eventfd or a self-pipe on POSIX,
// WSAPoll over a loopback socket pair on winpoll, PostQueuedCompletionStatus on
// iocp. A lost wake shows up here as a hung join rather than as a flaky timeout
// somewhere else.
TEST(ReactorTest, PostFromAnotherThreadRunsOnTheLoop) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    std::atomic<bool> ran{false};
    std::atomic<bool> finished{false};
    std::thread loop([&reactor, &finished] {
        (void)reactor.run();
        finished.store(true, std::memory_order_release);
    });

    // Let the loop reach its wait before posting, so the wake path is exercised
    // instead of the task being picked up by the first iteration.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    reactor.post([&ran, &reactor] {
        ran.store(true, std::memory_order_release);
        reactor.stop();
    });
    loop.join();

    EXPECT_TRUE(ran.load(std::memory_order_acquire));
    EXPECT_TRUE(finished.load(std::memory_order_acquire));
}

TEST(ReactorTest, RejectsInvalidTimers) {
    DefaultReactor reactor;
    CloseWatcher watcher(tinyrpc::INVALID_NATIVE_SOCKET);
    EXPECT_EQ(reactor.add_timer(nullptr, 10).error(), tinyrpc::ErrorCode::INVALID_ARGUMENT);
    ASSERT_TRUE(reactor.open().has_value());
    EXPECT_EQ(reactor.add_timer(nullptr, 10).error(), tinyrpc::ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(reactor.add_timer(&watcher, 0).error(), tinyrpc::ErrorCode::INVALID_ARGUMENT);
    ASSERT_TRUE(reactor.add_timer(&watcher, 10).has_value());
    EXPECT_EQ(reactor.add_timer(&watcher, 10).error(), tinyrpc::ErrorCode::INVALID_ARGUMENT);
    reactor.remove_timer(&watcher);
    reactor.remove_timer(&watcher);
}

TEST(ReactorTest, PeriodicTimerFiresOnTheLoop) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    std::atomic<int> ticks{0};
    ::tinyrpc::net::internal::PeriodicTimer timer(
        reactor, 10, [&ticks] { ticks.fetch_add(1, std::memory_order_relaxed); });
    ASSERT_TRUE(timer.valid());
    std::atomic<bool> finished{false};
    std::thread loop([&reactor, &finished] {
        (void)reactor.run();
        finished.store(true, std::memory_order_release);
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (ticks.load(std::memory_order_relaxed) == 0 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    reactor.stop();
    loop.join();
    EXPECT_GE(ticks.load(std::memory_order_relaxed), 1);
    EXPECT_TRUE(finished.load(std::memory_order_acquire));
}

}  // namespace
