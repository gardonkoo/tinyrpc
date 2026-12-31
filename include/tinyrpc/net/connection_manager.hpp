#ifndef TINYRPC_NET_CONNECTION_MANAGER_HPP
#define TINYRPC_NET_CONNECTION_MANAGER_HPP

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
#include "tinyrpc/net/acceptor.hpp"
#include "tinyrpc/net/connection.hpp"
#include "tinyrpc/net/internal/periodic_timer.hpp"
#include "tinyrpc/net/internal/reactor_io_driver.hpp"
#include "tinyrpc/net/io_driver.hpp"
#include "tinyrpc/net/listener.hpp"
#include "tinyrpc/net/reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/timer/timer_wheel.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc {

namespace detail {}  // namespace detail

// Owns every accepted server side connection of one endpoint.
//
// The manager accepts on its listener, builds a Connection per peer, enforces
// the connection cap, and drives all time based work from a TimerWheel: every
// connection gets its own idle deadline and closed connections are reaped on a
// periodic wheel timer. One low frequency timer only ticks the wheel; there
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

        // How long an accepted connection may go without producing plaintext before it is
        // closed. Zero disables the deadline. It is armed once, at accept, from a clock
        // rather than from a read, so a peer that trickles handshake bytes -- and is
        // therefore never idle -- cannot hold the connection open for ever.
        std::uint32_t handshake_timeout_ms = CONNECTION_HANDSHAKE_TIMEOUT_MS;

        // Asked once per accepted socket, after the peer address is read and before the
        // transport takes the descriptor: a peer over its share is refused while the descriptor
        // is still a bare accepted socket, before a handshake turns it into work. Returning
        // null refuses; what it returns is kept by the connection and given back when the
        // connection ends, so every close path releases the charge without a second hook.
        std::function<std::shared_ptr<net::AdmissionAccounting>(std::string_view peer)>
            admission_factory{};
    };

    ConnectionManager(Reactor& reactor, Connection::FrameHandler handler)
        : ConnectionManager(reactor, std::move(handler), Options{}) {}

    ConnectionManager(Reactor& reactor, Connection::FrameHandler handler, Options options)
        : driver_holder_(reactor),
          driver_(driver_holder_.get()),
          handler_(std::move(handler)),
          options_(normalize(options)) {}

    ConnectionManager(IoDriver& driver, Connection::FrameHandler handler)
        : ConnectionManager(driver, std::move(handler), Options{}) {}

    ConnectionManager(IoDriver& driver, Connection::FrameHandler handler, Options options)
        : driver_holder_(driver),
          driver_(driver_holder_.get()),
          handler_(std::move(handler)),
          options_(normalize(options)) {}

    ~ConnectionManager() { stop(); }

    ConnectionManager(const ConnectionManager&) = delete;
    ConnectionManager& operator=(const ConnectionManager&) = delete;

    // Creates the listener, registers it plus the idle timer, and logs the
    // bound endpoint. Port 0 lets the kernel choose.
    Expected<void> start(std::string_view ip, std::uint16_t port) {
        if (acceptor_) {
            return make_ok();
        }
        auto listener = listen_tcp(ip, port, SERVER_LISTEN_BACKLOG);
        if (!listener.has_value()) {
            TINYRPC_LOG_ERROR("failed to create listener on %s:%u", std::string(ip).c_str(), port);
            return listener.error();
        }
        const std::uint16_t bound = listener->port();

        auto acceptor = std::make_unique<Acceptor>(driver_, std::move(*listener),
                                                   [this] { return accept_pending(); });
        const Expected<void> accepted = acceptor->start();
        if (!accepted.has_value()) {
            TINYRPC_LOG_ERROR("failed to register listener with the reactor: %s",
                              std::string(tinyrpc::to_string(accepted.error())).c_str());
            return accepted.error();
        }
        acceptor_ = std::move(acceptor);
        port_ = bound;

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
        std::shared_ptr<net::AdmissionAccounting> admission;
        if (options_.admission_factory) {
            admission = options_.admission_factory(peer);
            if (admission == nullptr) {
                rejected_.fetch_add(1, std::memory_order_relaxed);
                TINYRPC_LOG_WARN("rejecting connection from %s: over its share",
                                 peer.empty() ? "unknown" : peer.c_str());
                return ErrorCode::RESOURCE_EXHAUSTED;
            }
        }
        std::unique_ptr<Transport> transport = make_transport(std::move(socket));
        if (transport == nullptr || !is_valid_native_socket(transport->fd())) {
            rejected_.fetch_add(1, std::memory_order_relaxed);
            TINYRPC_LOG_ERROR("rejecting connection: the transport factory returned no stream");
            return ErrorCode::INVALID_ARGUMENT;
        }
        auto connection = std::make_unique<Connection>(driver_, std::move(transport), id, handler_,
                                                       std::move(peer));
        connection->set_admission(std::move(admission));
        const auto added =
            driver_.add(connection->fd(), connection.get(), EventMask::READABLE | EventMask::EDGE);
        if (!added.has_value()) {
            rejected_.fetch_add(1, std::memory_order_relaxed);
            TINYRPC_LOG_ERROR("failed to register connection id=%llu: %s", id,
                              std::string(tinyrpc::to_string(added.error())).c_str());
            return added.error();
        }
        ++next_id_;
        const auto inserted = connections_.emplace(id, std::move(connection));
        live_.fetch_add(1, std::memory_order_relaxed);
        accepted_.fetch_add(1, std::memory_order_relaxed);
        schedule_idle(id);
        schedule_handshake_deadline(id, *inserted.first->second);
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

    // Connections closed because their record layer never came up. An operator reads this
    // next to idle_closed_count(): both mean the peer went quiet, but this one went quiet
    // mid handshake, which is what a port scan looks like from here.
    std::uint64_t handshake_timeout_closed_count() const noexcept {
        return handshake_timeout_closed_.load(std::memory_order_relaxed);
    }

    std::uint64_t idle_closed_count() const noexcept {
        return idle_closed_.load(std::memory_order_relaxed);
    }

    const Options& options() const noexcept { return options_; }

    // Answers `id` on behalf of a handler that ran on another thread.
    //
    // Reactor thread only: the caller reaches this through Reactor::post(),
    // the same way adopt() is used by the round robin acceptor. A missing
    // connection is reported rather than skipped, because only the caller can
    // tell an expected disconnect from a lost reply.
    //
    // The answer also closes one in-flight slot, which reopens reading when the
    // window was full. The frames that arrived meanwhile are already in the read
    // buffer, and no readiness edge reports those, so this pumps them here.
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
        if (!sent.has_value() && connection.closed()) {
            // The write path broke, and the reply is never going to move: the connection is over
            // and the slot it held went with it. Erasing here runs the close hook while whoever
            // keeps per-connection state can still hear it, instead of leaving a dead peer listed
            // until the next sweep.
            TINYRPC_LOG_WARN("answer to connection id=%llu failed: %s", id,
                             std::string(tinyrpc::to_string(sent.error())).c_str());
            erase_connection(iterator);
            return sent;
        }
        if (connection.finish_request(header.request_id) && !connection.closed()) {
            (void)connection.pump_frames();
        }
        return sent;
    }

    // Gives back one in-flight slot for a request that ended without a response
    // frame: a caller cancel or a server shutdown. Reactor thread only. When the
    // window was full, frames already buffered are pumped here, because no new
    // readiness edge reports them.
    void finish_request(std::uint64_t id, std::uint64_t request_id) {
        const auto iterator = connections_.find(id);
        if (iterator == connections_.end()) {
            return;
        }
        Connection& connection = *iterator->second;
        if (connection.finish_request(request_id) && !connection.closed()) {
            (void)connection.pump_frames();
        }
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

    // The wheel runs in this timeline, origin included: the manager hands its clock over once
    // in start_clock() and never has to keep a second copy of it.
    static std::uint64_t now_ms() noexcept {
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now().time_since_epoch())
                             .count();
        return static_cast<std::uint64_t>(now);
    }

    Expected<void> start_clock() {
        auto timer = std::make_unique<::tinyrpc::net::internal::PeriodicTimer>(
            driver_, options_.tick_ms, [this] { wheel_.advance(now_ms()); });
        if (!timer->valid()) {
            TINYRPC_LOG_ERROR("failed to create the timer wheel clock");
            return ErrorCode::SOCKET_IO_ERROR;
        }
        // Before anything is armed against the wheel, and only once per wheel: a second start
        // after a stop must not move the origin out from under the deadlines the first run
        // left on it.
        wheel_.start(now_ms());
        clock_ = std::move(timer);
        started_ = true;
        schedule_reap();
        return make_ok();
    }

    void schedule_idle(std::uint64_t id) {
        if (options_.idle_timeout_ms == 0) {
            return;
        }
        wheel_.schedule(options_.idle_timeout_ms, [this, id] { on_idle_deadline(id); });
    }

    // Arms the one deadline a connection gets before its record layer exists. A transport
    // that already hands plaintext over -- every plain connection, and a factory that
    // finished its work before returning -- needs no entry on the wheel at all.
    void schedule_handshake_deadline(std::uint64_t id, const Connection& connection) {
        if (options_.handshake_timeout_ms == 0 || connection.plaintext_ready()) {
            return;
        }
        wheel_.schedule(options_.handshake_timeout_ms, [this, id] { on_handshake_deadline(id); });
    }

    // Runs at the deadline armed when the connection was accepted. One that came up in the
    // meantime is left alone; one that did not is a peer holding half a handshake, and it is
    // closed here instead of at the idle sweep it would otherwise survive.
    void on_handshake_deadline(std::uint64_t id) {
        const auto iterator = connections_.find(id);
        if (iterator == connections_.end() || iterator->second->plaintext_ready()) {
            return;
        }
        handshake_timeout_closed_.fetch_add(1, std::memory_order_relaxed);
        TINYRPC_LOG_INFO("connection id=%llu closed: no plaintext %u ms after accept", id,
                         options_.handshake_timeout_ms);
        erase_connection(iterator);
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
            FdGuard accepted;
            const IoResult result = driver_.accept(acceptor_->fd(), accepted);
            if (!result.ok() || !accepted.valid()) {
                if (result.would_block() || result.interrupted()) {
                    return true;
                }
                TINYRPC_LOG_WARN("accept failed: status=%u", static_cast<unsigned>(result.status));
                return true;
            }
            (void)adopt(std::move(accepted));
        }
    }

    ::tinyrpc::net::internal::IoDriverHolder driver_holder_;
    IoDriver& driver_;
    Connection::FrameHandler handler_;
    std::function<void(std::uint64_t)> close_hook_;
    Options options_;
    std::unique_ptr<Acceptor> acceptor_;
    std::unique_ptr<::tinyrpc::net::internal::PeriodicTimer> clock_;
    TimerWheel wheel_{TIMER_WHEEL_SLOT_COUNT, TIMER_WHEEL_TICK_MS};
    std::unordered_map<std::uint64_t, std::unique_ptr<Connection>> connections_;
    std::uint64_t next_id_ = 1;
    bool started_ = false;
    std::uint16_t port_ = 0;
    std::atomic<std::size_t> live_{0};
    std::atomic<std::uint64_t> accepted_{0};
    std::atomic<std::uint64_t> rejected_{0};
    std::atomic<std::uint64_t> idle_closed_{0};
    std::atomic<std::uint64_t> handshake_timeout_closed_{0};
};

}  // namespace tinyrpc

#endif  // TINYRPC_NET_CONNECTION_MANAGER_HPP
