#include <sys/socket.h>
#include <sys/types.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/net/epoll_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/wakeup.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace {

using tinyrpc::EpollReactor;
using tinyrpc::EventHandler;
using tinyrpc::EventMask;
using tinyrpc::FdGuard;
using tinyrpc::Wakeup;

// Echoes everything it reads back to the peer; used to exercise epoll ET.
class EchoConnection : public EventHandler {
public:
    EchoConnection(EpollReactor& reactor, FdGuard socket)
        : reactor_(reactor), socket_(std::move(socket)) {}

    ~EchoConnection() override { (void)reactor_.remove(socket_.get()); }

    bool handle_read() override {
        std::uint8_t buffer[tinyrpc::CONNECTION_READ_BUFFER_SIZE];
        bool peer_closed = false;
        const auto received =
            tinyrpc::read_available(socket_.get(), buffer, sizeof(buffer), peer_closed);
        if (!received.has_value()) {
            return false;
        }
        std::size_t offset = 0;
        while (offset < received.value()) {
            const ssize_t sent =
                ::send(socket_.get(), buffer + offset, received.value() - offset, MSG_NOSIGNAL);
            if (sent > 0) {
                offset += static_cast<std::size_t>(sent);
                continue;
            }
            if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                break;
            }
            if (sent < 0 && errno == EINTR) {
                continue;
            }
            return false;
        }
        return !peer_closed;
    }

    bool handle_write() override { return true; }

    void handle_error() override {}

    int fd() const override { return socket_.get(); }

private:
    EpollReactor& reactor_;
    FdGuard socket_;
};

class EchoServer : public EventHandler {
public:
    EchoServer(EpollReactor& reactor, FdGuard listener)
        : reactor_(reactor), listener_(std::move(listener)) {}

    bool handle_read() override {
        for (;;) {
            auto connection = tinyrpc::accept_connection(listener_.get());
            if (!connection.has_value()) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    return true;
                }
                return errno == EINTR;
            }
            auto handler = std::make_unique<EchoConnection>(reactor_, std::move(*connection));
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

    int fd() const override { return listener_.get(); }

    std::size_t connection_count() const { return connections_.size(); }

private:
    EpollReactor& reactor_;
    FdGuard listener_;
    std::vector<std::unique_ptr<EchoConnection>> connections_;
};

TEST(WakeupTest, NotifyDrainsOnce) {
    Wakeup wakeup;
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

TEST(ReactorTest, OpensDescriptors) {
    EpollReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    EXPECT_TRUE(reactor.is_open());
    EXPECT_GE(reactor.epoll_fd(), 0);
    EXPECT_TRUE(reactor.open().has_value());  // idempotent
}

TEST(ReactorTest, RejectsInvalidHandler) {
    EpollReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    const auto result = reactor.add(-1, nullptr);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), tinyrpc::ErrorCode::INVALID_ARGUMENT);
}

TEST(ReactorTest, StopWakesBlockedLoop) {
    EpollReactor reactor;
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

    EpollReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    EchoServer server(reactor, std::move(*listener));
    ASSERT_TRUE(
        reactor.add(server.fd(), &server, EventMask::READABLE | EventMask::EDGE).has_value());

    std::thread loop([&reactor] { (void)reactor.run(); });

    auto client = tinyrpc::connect_tcp("127.0.0.1", port.value());
    ASSERT_TRUE(client.has_value());

    const char* first = "hello";
    ASSERT_EQ(::send(client->get(), first, 5, MSG_NOSIGNAL), 5);

    std::uint8_t reply[64] = {};
    std::size_t received = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (received < 5 && std::chrono::steady_clock::now() < deadline) {
        const ssize_t count = ::recv(client->get(), reply + received, 5 - received, 0);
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
    ASSERT_EQ(::send(client->get(), second, 5, MSG_NOSIGNAL), 5);
    received = 0;
    while (received < 5 && std::chrono::steady_clock::now() < deadline) {
        const ssize_t count = ::recv(client->get(), reply + received, 5 - received, 0);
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

    EXPECT_GE(reactor.dispatched_event_count(), 2U);
    EXPECT_EQ(server.connection_count(), 1U);
}

TEST(ReactorTest, RejectsInvalidModify) {
    EpollReactor reactor;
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
    explicit CloseWatcher(int fd) : fd_(fd) {}

    bool handle_read() override {
        reads.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    bool handle_write() override { return true; }

    void handle_error() override { errors.fetch_add(1, std::memory_order_relaxed); }

    int fd() const override { return fd_; }

    std::atomic<int> reads{0};
    std::atomic<int> errors{0};

private:
    int fd_;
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
    auto accepted = tinyrpc::accept_connection(listener->get());
    ASSERT_TRUE(accepted.has_value());

    EpollReactor reactor;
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

}  // namespace
