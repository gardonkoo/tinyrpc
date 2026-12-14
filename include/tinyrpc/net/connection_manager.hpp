#ifndef TINYRPC_NET_CONNECTION_MANAGER_HPP
#define TINYRPC_NET_CONNECTION_MANAGER_HPP

#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <time.h>

#include <atomic>
#include <chrono>
#include <cstddef>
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
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/timer/timer_wheel.hpp"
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

// Periodic timerfd that clocks the timing wheel; one tick per advance.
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
// the connection cap, and drives all time based work from a TimerWheel: every
// connection gets its own idle deadline and closed connections are reaped on a
// periodic wheel timer. One low frequency timerfd only ticks the wheel; there
// is no per tick table scan. Like the reactor it is single threaded: start()
// and stop() must run on the reactor thread, while the counter accessors are
// safe to read from anywhere.
class ConnectionManager {
public:
    struct Options {
        std::size_t max_connections = SERVER_MAX_CONNECTION_COUNT;
        std::uint32_t idle_timeout_ms = SERVER_CONNECTION_IDLE_TIMEOUT_SECONDS * 1000U;
        std::uint32_t idle_sweep_interval_ms = CONNECTION_IDLE_SWEEP_INTERVAL_MS;
        std::uint32_t tick_ms = TIMER_WHEEL_TICK_MS;

        // Builds the byte stream for an accepted socket. Empty means plain TCP;
        // this is the seam an encrypted transport plugs into, so framing, the read
        // buffer, the write backlog and the reactor stay exactly as they are. The
        // factory owns the descriptor it is handed.
        std::function<std::unique_ptr<Transport>(FdGuard)> transport_factory{};
        // Lets several managers bind the same port, one per reactor thread.
        bool reuse_port = false;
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
        auto listener = create_tcp_listener(ip, port, SERVER_LISTEN_BACKLOG, options_.reuse_port);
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

        if (const Expected<void> clock = start_clock(); !clock.has_value()) {
            acceptor_.reset();
            port_ = 0;
            return clock.error();
        }

        TINYRPC_LOG_INFO("listening on %s:%u (max_connections=%zu, idle_timeout_ms=%u, tick_ms=%u)",
                         std::string(ip).c_str(), port_, options_.max_connections,
                         options_.idle_timeout_ms, options_.tick_ms);
        return make_ok();
    }

    // Starts the idle timer without owning a listener. Used when one shared
    // listener is dispatched across several reactors.
    Expected<void> start_shared(std::uint16_t port) {
        if (started_) {
            return make_ok();
        }
        port_ = port;
        const Expected<void> clock = start_clock();
        if (!clock.has_value()) {
            port_ = 0;
            return clock.error();
        }
        return make_ok();
    }

    // The byte stream for a freshly accepted socket: whatever the factory builds,
    // or plain TCP. Kept separate so adopt() reads as one decision and the TLS
    // change has a single place to hook.
    std::unique_ptr<Transport> make_transport(FdGuard socket) {
        if (!options_.transport_factory) {
            return std::make_unique<PlainTransport>(std::move(socket));
        }
        return options_.transport_factory(std::move(socket));
    }

    // Adopts an already accepted socket. Must run on this manager's reactor
    // thread; the shared listener dispatcher posts it there.
    Expected<void> adopt(FdGuard socket) {
        if (!started_ || !socket.valid()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (connections_.size() >= options_.max_connections) {
            rejected_.fetch_add(1, std::memory_order_relaxed);
            TINYRPC_LOG_WARN("rejecting connection: limit %zu reached", options_.max_connections);
            return ErrorCode::RESOURCE_EXHAUSTED;
        }

        const std::uint64_t id = next_id_;
        // Read before the transport takes the descriptor: a TLS transport owns it from
        // then on, and the address belongs to the connection rather than to one call.
        std::string peer = peer_text(socket.get());
        std::unique_ptr<Transport> transport = make_transport(std::move(socket));
        if (transport == nullptr || transport->fd() < 0) {
            rejected_.fetch_add(1, std::memory_order_relaxed);
            TINYRPC_LOG_ERROR("rejecting connection: the transport factory returned no stream");
            return ErrorCode::INVALID_ARGUMENT;
        }
        auto connection = std::make_unique<Connection>(reactor_, std::move(transport), id, handler_,
                                                       std::move(peer));
        const auto added =
            reactor_.add(connection->fd(), connection.get(), EpollReactor::READ_EVENTS | EPOLLET);
        if (!added.has_value()) {
            rejected_.fetch_add(1, std::memory_order_relaxed);
            TINYRPC_LOG_ERROR("failed to register connection id=%llu: %s", id,
                              std::string(tinyrpc::to_string(added.error())).c_str());
            return added.error();
        }
        ++next_id_;
        connections_.emplace(id, std::move(connection));
        live_.fetch_add(1, std::memory_order_relaxed);
        accepted_.fetch_add(1, std::memory_order_relaxed);
        schedule_idle(id);
        TINYRPC_LOG_DEBUG("accepted connection id=%llu, live=%zu", id, connections_.size());
        return make_ok();
    }

    // Closes every connection, the listener and the clock. Reactor thread only.
    void stop() {
        started_ = false;
        clock_.reset();
        acceptor_.reset();
        wheel_.clear();
        if (!connections_.empty()) {
            TINYRPC_LOG_INFO("closing %zu live connections", connections_.size());
        }
        connections_.clear();
        live_.store(0, std::memory_order_relaxed);
        port_ = 0;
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

    // Answers `id` on behalf of a handler that ran on another thread.
    //
    // Reactor thread only: the caller reaches this through EpollReactor::post(),
    // the same way adopt() is used by the round robin acceptor. A missing
    // connection is reported rather than skipped, because only the caller can
    // tell an expected disconnect from a lost reply.
    //
    // The answer also closes one in-flight slot, which reopens reading when the
    // window was full. The frames that arrived meanwhile are already in the read
    // buffer, and no epoll edge reports those, so this pumps them here.
    Expected<void> send_response(std::uint64_t id, const codec::FrameHeader& header,
                                 BufferView service_name, BufferView method_name,
                                 BufferView payload) {
        const auto iterator = connections_.find(id);
        if (iterator == connections_.end()) {
            return ErrorCode::NOT_FOUND;
        }
        Connection& connection = *iterator->second;
        // The payload is the caller's to hold for the length of this call — a stream message
        // that was posted to the reactor, with its own buffer — so it is written from there.
        const Expected<void> sent =
            connection.send_frame_scattered(header, service_name, method_name, payload);
        if (connection.finish_request() && !connection.closed()) {
            (void)connection.pump_frames();
        }
        return sent;
    }

    // Arms `task` on the same timing wheel that sweeps idle connections, so a
    // waiter does not need a clock of its own. Resolution is one
    // TIMER_WHEEL_TICK_MS and the delay is clamped by the caller.
    //
    // Reactor thread only, and only while the manager is started: a wheel with no
    // tick behind it would never fire, so returning 0 lets the caller skip the
    // bookkeeping instead of arming a timer that cannot run.
    std::uint64_t schedule_timer(std::uint32_t delay_ms, std::function<void()> task) {
        if (clock_ == nullptr) {
            return 0;
        }
        return wheel_.schedule(delay_ms, std::move(task));
    }

    // Reactor thread only. A timer that is already firing is unaffected, so
    // cancelling from the completion of the very request it guards is safe.
    bool cancel_timer(std::uint64_t id) { return id != 0 && wheel_.cancel(id); }

    // Called once for every connection that goes away, with the id it had. The server uses
    // it to release the streams that connection owned: without it a stream whose peer
    // vanished would sit in the registry until its deadline.
    //
    // Reactor thread only: it is what erases the connection, so a hook that walks the
    // reactor's own structures runs where they cannot change under it.
    void set_close_hook(std::function<void(std::uint64_t)> hook) { close_hook_ = std::move(hook); }

private:
    static Options normalize(Options options) {
        if (options.max_connections == 0) {
            options.max_connections = 1;
        }
        if (options.idle_sweep_interval_ms == 0) {
            options.idle_sweep_interval_ms = CONNECTION_IDLE_SWEEP_INTERVAL_MS;
        }
        if (options.tick_ms == 0) {
            options.tick_ms = TIMER_WHEEL_TICK_MS;
        }
        return options;
    }

    std::uint64_t now_ms() const noexcept {
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now().time_since_epoch())
                             .count();
        return static_cast<std::uint64_t>(now) - wheel_ms_base_;
    }

    Expected<void> start_clock() {
        auto timer = std::make_unique<detail::PeriodicTimer>(reactor_, options_.tick_ms,
                                                             [this] { wheel_.advance(now_ms()); });
        if (!timer->valid()) {
            TINYRPC_LOG_ERROR("failed to create the timer wheel clock");
            return ErrorCode::SOCKET_ERROR;
        }
        const auto timer_added =
            reactor_.add(timer->fd(), timer.get(), EpollReactor::READ_EVENTS | EPOLLET);
        if (!timer_added.has_value()) {
            return timer_added.error();
        }
        clock_ = std::move(timer);
        started_ = true;
        wheel_ms_base_ =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                           std::chrono::steady_clock::now().time_since_epoch())
                                           .count());
        schedule_reap();
        return make_ok();
    }

    void schedule_idle(std::uint64_t id) {
        if (options_.idle_timeout_ms == 0) {
            return;
        }
        wheel_.schedule(options_.idle_timeout_ms, [this, id] { on_idle_deadline(id); });
    }

    // Runs when a connection's idle deadline elapses. The deadline is lazy: an
    // active connection is simply rescheduled for the remaining time.
    void on_idle_deadline(std::uint64_t id) {
        const auto iterator = connections_.find(id);
        if (iterator == connections_.end()) {
            return;
        }
        Connection& connection = *iterator->second;
        if (connection.closed()) {
            erase_connection(iterator);
            return;
        }
        const auto idle = std::chrono::steady_clock::now() - connection.last_active();
        if (idle >= std::chrono::milliseconds(options_.idle_timeout_ms)) {
            idle_closed_.fetch_add(1, std::memory_order_relaxed);
            TINYRPC_LOG_INFO("connection id=%llu idle timeout after %u ms", id,
                             options_.idle_timeout_ms);
            erase_connection(iterator);
            return;
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(idle).count();
        auto remaining = static_cast<std::int64_t>(options_.idle_timeout_ms) - elapsed;
        if (remaining < 1) {
            remaining = 1;
        }
        wheel_.schedule(static_cast<std::uint32_t>(remaining),
                        [this, id] { on_idle_deadline(id); });
    }

    void schedule_reap() {
        if (!started_) {
            return;
        }
        wheel_.schedule(options_.idle_sweep_interval_ms, [this] { reap_closed(); });
    }

    // Erases peers that closed themselves; their idle timers become no-ops.
    void reap_closed() {
        if (!started_) {
            return;
        }
        std::size_t removed = 0;
        for (auto iterator = connections_.begin(); iterator != connections_.end();) {
            if (!iterator->second->closed()) {
                ++iterator;
                continue;
            }
            iterator = erase_connection(iterator);
            ++removed;
        }
        if (removed > 0) {
            TINYRPC_LOG_DEBUG("reaped %zu closed connections, live=%zu", removed,
                              connections_.size());
        }
        schedule_reap();
    }

    std::unordered_map<std::uint64_t, std::unique_ptr<Connection>>::iterator erase_connection(
        std::unordered_map<std::uint64_t, std::unique_ptr<Connection>>::iterator iterator) {
        const std::uint64_t id = iterator->first;
        auto next = connections_.erase(iterator);
        live_.fetch_sub(1, std::memory_order_relaxed);
        // Whoever keeps per connection state is told here, before anything else can
        // recycle the id. The hook runs on the reactor thread, the one place a connection
        // is created and destroyed, so an implementation may walk its own structures.
        if (close_hook_) {
            close_hook_(id);
        }
        return next;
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
            (void)adopt(std::move(*accepted));
        }
    }

    EpollReactor& reactor_;
    Connection::FrameHandler handler_;
    std::function<void(std::uint64_t)> close_hook_;
    Options options_;
    std::unique_ptr<detail::AcceptHandler> acceptor_;
    std::unique_ptr<detail::PeriodicTimer> clock_;
    TimerWheel wheel_{TIMER_WHEEL_SLOT_COUNT, TIMER_WHEEL_TICK_MS};
    std::unordered_map<std::uint64_t, std::unique_ptr<Connection>> connections_;
    std::uint64_t next_id_ = 1;
    std::uint64_t wheel_ms_base_ = 0;
    bool started_ = false;
    std::uint16_t port_ = 0;
    std::atomic<std::size_t> live_{0};
    std::atomic<std::uint64_t> accepted_{0};
    std::atomic<std::uint64_t> rejected_{0};
    std::atomic<std::uint64_t> idle_closed_{0};
};

}  // namespace tinyrpc

#endif  // TINYRPC_NET_CONNECTION_MANAGER_HPP
