#ifndef TINYRPC_NET_CONNECTION_MANAGER_HPP
#define TINYRPC_NET_CONNECTION_MANAGER_HPP

#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <time.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/connection.hpp"
#include "tinyrpc/net/epoll_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc {

namespace detail {

// Accepts pending peers; the callback returns false to stop listening.
class AcceptHandler : public EventHandler {
public:
    AcceptHandler(EpollReactor& reactor, FdGuard listener, std::function<bool()> on_accept)
        : reactor_(reactor), listener_(std::move(listener)), on_accept_(std::move(on_accept)) {}

    ~AcceptHandler() override { (void)reactor_.remove(listener_.get()); }

    bool handle_read() override { return on_accept_ ? on_accept_() : false; }

    bool handle_write() override { return true; }

    void handle_error() override {
        TINYRPC_LOG_ERROR("listener reported an epoll error");
        (void)reactor_.remove(listener_.get());
    }

    int fd() const override { return listener_.get(); }

private:
    EpollReactor& reactor_;
    FdGuard listener_;
    std::function<bool()> on_accept_;
};

// Periodic timerfd used for idle sweeps until the timer wheel takes over.
class PeriodicTimer : public EventHandler {
public:
    PeriodicTimer(EpollReactor& reactor, std::uint32_t interval_ms, std::function<void()> on_tick)
        : reactor_(reactor), on_tick_(std::move(on_tick)) {
        fd_.reset(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC));
        if (!fd_.valid()) {
            return;
        }
        itimerspec spec{};
        spec.it_interval.tv_sec = interval_ms / 1000U;
        spec.it_interval.tv_nsec = static_cast<long>(interval_ms % 1000U) * 1000000L;
        spec.it_value = spec.it_interval;
        if (::timerfd_settime(fd_.get(), 0, &spec, nullptr) < 0) {
            fd_.reset();
        }
    }

    ~PeriodicTimer() override {
        if (fd_.valid()) {
            (void)reactor_.remove(fd_.get());
        }
    }

    bool valid() const noexcept { return fd_.valid(); }

    bool handle_read() override {
        std::uint64_t expirations = 0;
        const ssize_t ignored = ::read(fd_.get(), &expirations, sizeof(expirations));
        (void)ignored;
        if (on_tick_) {
            on_tick_();
        }
        return true;
    }

    bool handle_write() override { return true; }

    void handle_error() override {
        TINYRPC_LOG_WARN("timer reported an epoll error");
        (void)reactor_.remove(fd_.get());
    }

    int fd() const override { return fd_.get(); }

private:
    EpollReactor& reactor_;
    FdGuard fd_;
    std::function<void()> on_tick_;
};

}  // namespace detail

// Owns every accepted server side connection of one endpoint.
//
// The manager accepts on its listener, builds a Connection per peer, enforces
// the connection cap, and reaps closed or idle connections from a periodic
// timerfd tick. Like the reactor it is single threaded: start(), stop() and
// purge_idle() must run on the reactor thread, while the counter accessors are
// safe to read from anywhere.
class ConnectionManager {
public:
    struct Options {
        std::size_t max_connections = SERVER_MAX_CONNECTION_COUNT;
        std::uint32_t idle_timeout_ms = SERVER_CONNECTION_IDLE_TIMEOUT_SECONDS * 1000U;
        std::uint32_t idle_sweep_interval_ms = CONNECTION_IDLE_SWEEP_INTERVAL_MS;
    };

    ConnectionManager(EpollReactor& reactor, Connection::FrameHandler handler)
        : ConnectionManager(reactor, std::move(handler), Options{}) {}

    ConnectionManager(EpollReactor& reactor, Connection::FrameHandler handler, Options options)
        : reactor_(reactor), handler_(std::move(handler)), options_(normalize(options)) {}

    ~ConnectionManager() { stop(); }

    ConnectionManager(const ConnectionManager&) = delete;
    ConnectionManager& operator=(const ConnectionManager&) = delete;

    // Creates the listener, registers it plus the idle timer, and logs the
    // bound endpoint. Port 0 lets the kernel choose.
    Expected<void> start(std::string_view ip, std::uint16_t port) {
        if (acceptor_) {
            return make_ok();
        }
        auto listener = create_tcp_listener(ip, port);
        if (!listener.has_value()) {
            TINYRPC_LOG_ERROR("failed to create listener on %s:%u", std::string(ip).c_str(), port);
            return listener.error();
        }
        const auto bound = bound_port(listener->get());
        if (!bound.has_value()) {
            return bound.error();
        }

        auto acceptor = std::make_unique<detail::AcceptHandler>(
            reactor_, std::move(*listener), [this] { return accept_pending(); });
        const auto accepted =
            reactor_.add(acceptor->fd(), acceptor.get(), EpollReactor::READ_EVENTS | EPOLLET);
        if (!accepted.has_value()) {
            TINYRPC_LOG_ERROR("failed to register listener with the reactor: %s",
                              std::string(tinyrpc::to_string(accepted.error())).c_str());
            return accepted.error();
        }
        acceptor_ = std::move(acceptor);
        port_ = bound.value();

        auto timer = std::make_unique<detail::PeriodicTimer>(
            reactor_, options_.idle_sweep_interval_ms, [this] { purge_idle(); });
        if (!timer->valid()) {
            TINYRPC_LOG_ERROR("failed to create the idle sweep timer");
            acceptor_.reset();
            port_ = 0;
            return ErrorCode::SOCKET_ERROR;
        }
        const auto timer_added =
            reactor_.add(timer->fd(), timer.get(), EpollReactor::READ_EVENTS | EPOLLET);
        if (!timer_added.has_value()) {
            acceptor_.reset();
            timer.reset();
            port_ = 0;
            return timer_added.error();
        }
        timer_ = std::move(timer);

        TINYRPC_LOG_INFO("listening on %s:%u (max_connections=%zu, idle_timeout_ms=%u)",
                         std::string(ip).c_str(), port_, options_.max_connections,
                         options_.idle_timeout_ms);
        return make_ok();
    }

    // Closes every connection, the listener and the timer. Reactor thread only.
    void stop() {
        timer_.reset();
        acceptor_.reset();
        if (!connections_.empty()) {
            TINYRPC_LOG_INFO("closing %zu live connections", connections_.size());
        }
        connections_.clear();
        live_.store(0, std::memory_order_relaxed);
        port_ = 0;
    }

    // Reactor thread only: erases closed connections and idle ones.
    std::size_t purge_idle() {
        const auto now = std::chrono::steady_clock::now();
        std::size_t removed = 0;
        for (auto iterator = connections_.begin(); iterator != connections_.end();) {
            Connection& connection = *iterator->second;
            const bool closed = connection.closed();
            const bool expired = !closed && options_.idle_timeout_ms > 0 &&
                                 (now - connection.last_active()) >=
                                     std::chrono::milliseconds(options_.idle_timeout_ms);
            if (!closed && !expired) {
                ++iterator;
                continue;
            }
            if (expired) {
                idle_closed_.fetch_add(1, std::memory_order_relaxed);
                TINYRPC_LOG_INFO("connection id=%llu idle timeout after %u ms", connection.id(),
                                 options_.idle_timeout_ms);
            }
            iterator = connections_.erase(iterator);
            live_.fetch_sub(1, std::memory_order_relaxed);
            ++removed;
        }
        return removed;
    }

    std::uint16_t port() const noexcept { return port_; }

    std::size_t connection_count() const noexcept { return live_.load(std::memory_order_relaxed); }

    std::uint64_t accepted_count() const noexcept {
        return accepted_.load(std::memory_order_relaxed);
    }

    std::uint64_t rejected_count() const noexcept {
        return rejected_.load(std::memory_order_relaxed);
    }

    std::uint64_t idle_closed_count() const noexcept {
        return idle_closed_.load(std::memory_order_relaxed);
    }

    const Options& options() const noexcept { return options_; }

private:
    static Options normalize(Options options) {
        if (options.max_connections == 0) {
            options.max_connections = 1;
        }
        if (options.idle_sweep_interval_ms == 0) {
            options.idle_sweep_interval_ms = CONNECTION_IDLE_SWEEP_INTERVAL_MS;
        }
        return options;
    }

    bool accept_pending() {
        for (;;) {
            auto accepted = accept_connection(acceptor_->fd());
            if (!accepted.has_value()) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    return true;
                }
                if (errno == EINTR) {
                    continue;
                }
                TINYRPC_LOG_WARN("accept failed: errno=%d", errno);
                return true;
            }
            if (connections_.size() >= options_.max_connections) {
                rejected_.fetch_add(1, std::memory_order_relaxed);
                TINYRPC_LOG_WARN("rejecting connection: limit %zu reached",
                                 options_.max_connections);
                continue;
            }

            const std::uint64_t id = next_id_;
            auto connection =
                std::make_unique<Connection>(reactor_, std::move(*accepted), id, handler_);
            const auto added = reactor_.add(connection->fd(), connection.get(),
                                            EpollReactor::READ_EVENTS | EPOLLET);
            if (!added.has_value()) {
                rejected_.fetch_add(1, std::memory_order_relaxed);
                TINYRPC_LOG_ERROR("failed to register connection id=%llu: %s", id,
                                  std::string(tinyrpc::to_string(added.error())).c_str());
                continue;
            }
            ++next_id_;
            connections_.emplace(id, std::move(connection));
            live_.fetch_add(1, std::memory_order_relaxed);
            accepted_.fetch_add(1, std::memory_order_relaxed);
            TINYRPC_LOG_DEBUG("accepted connection id=%llu, live=%zu", id, connections_.size());
        }
    }

    EpollReactor& reactor_;
    Connection::FrameHandler handler_;
    Options options_;
    std::unique_ptr<detail::AcceptHandler> acceptor_;
    std::unique_ptr<detail::PeriodicTimer> timer_;
    std::unordered_map<std::uint64_t, std::unique_ptr<Connection>> connections_;
    std::uint64_t next_id_ = 1;
    std::uint16_t port_ = 0;
    std::atomic<std::size_t> live_{0};
    std::atomic<std::uint64_t> accepted_{0};
    std::atomic<std::uint64_t> rejected_{0};
    std::atomic<std::uint64_t> idle_closed_{0};
};

}  // namespace tinyrpc

#endif  // TINYRPC_NET_CONNECTION_MANAGER_HPP
