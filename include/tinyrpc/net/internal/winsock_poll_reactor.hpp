#ifndef TINYRPC_NET_WINSOCK_POLL_REACTOR_HPP
#define TINYRPC_NET_WINSOCK_POLL_REACTOR_HPP

#include "tinyrpc/net/internal/io_backend.hpp"

#if defined(TINYRPC_IO_WINSOCK)
#include "tinyrpc/net/internal/winsock_headers.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/internal/socket_error.hpp"
#include "tinyrpc/net/internal/winsock.hpp"
#include "tinyrpc/net/reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/fd_guard.hpp"
#include "tinyrpc/util/internal/blocking.hpp"

namespace tinyrpc::net::internal {

// Single threaded Winsock readiness reactor used by the upper network layer on
// native Windows. The IOCP completion stack (`IocpEventLoop` and
// `IocpCompletionDriver`) owns the completion model; `Connection` and the
// servers consume this readiness `Reactor` through `ReactorIoDriver`, which
// keeps their state machine identical to POSIX while the socket handles are
// native `SOCKET`s.
//
// WSAPoll is level triggered, so the edge latch below is the same one
// PollReactor uses: a suspended reader hides queued bytes until modify() arms
// the descriptor again, and write/hangup readiness latches after a callback
// that left the socket ready.
class WinsockPollReactor final : public Reactor {
public:
    WinsockPollReactor() = default;
    ~WinsockPollReactor() override = default;

    WinsockPollReactor(const WinsockPollReactor&) = delete;
    WinsockPollReactor& operator=(const WinsockPollReactor&) = delete;

    Expected<void> open() override {
        if (is_open()) {
            return make_ok();
        }
        const Expected<void> winsock = ensure_winsock();
        if (!winsock) {
            return winsock;
        }
        const Expected<void> created = open_wake_pair();
        if (!created) {
            return created;
        }
        TINYRPC_LOG_DEBUG("reactor opened: winsock wake socket=%llu",
                          static_cast<unsigned long long>(wake_read_.get()));
        running_.store(true, std::memory_order_release);
        return make_ok();
    }

    bool is_open() const noexcept override { return wake_read_.valid(); }

    Expected<void> add(NativeSocket fd, EventHandler* handler,
                       EventMask events = EventMask::READABLE | EventMask::EDGE) override {
        if (!is_open() || !is_valid_native_socket(fd) || handler == nullptr) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (handlers_.find(fd) != handlers_.end()) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        handlers_.emplace(fd, Registration{handler, events, 0, 0});
        return make_ok();
    }

    Expected<void> modify(NativeSocket fd, EventMask events) override {
        if (!is_open() || !is_valid_native_socket(fd)) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        const auto found = handlers_.find(fd);
        if (found == handlers_.end()) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        found->second.events = events;
        found->second.latched = 0;
        ++found->second.generation;
        return make_ok();
    }

    Expected<void> remove(NativeSocket fd) override {
        if (!is_open() || !is_valid_native_socket(fd)) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        const auto found = handlers_.find(fd);
        if (found == handlers_.end()) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        handlers_.erase(found);
        return make_ok();
    }

    Expected<void> add_timer(EventHandler* handler, std::uint32_t interval_ms) override {
        if (!is_open() || handler == nullptr || interval_ms == 0) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (timers_.find(handler) != timers_.end()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        timers_.emplace(handler, TimerState{interval_ms,
                                            Clock::now() + std::chrono::milliseconds(interval_ms)});
        return make_ok();
    }

    void remove_timer(EventHandler* handler) override { (void)timers_.erase(handler); }

    Expected<void> run() override {
        if (!is_open()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        while (running_.load(std::memory_order_acquire)) {
            std::vector<WSAPOLLFD> fds;
            fds.reserve(handlers_.size() + 1);
            WSAPOLLFD wake_poll{};
            wake_poll.fd = wake_read_.get();
            wake_poll.events = POLLRDNORM;
            wake_poll.revents = 0;
            fds.push_back(wake_poll);
            for (const auto& entry : handlers_) {
                WSAPOLLFD item{};
                item.fd = entry.first;
                item.events = to_poll_events(entry.second);
                item.revents = 0;
                fds.push_back(item);
            }

            const int ready =
                ::WSAPoll(fds.data(), static_cast<ULONG>(fds.size()), compute_timeout_ms());
            if (ready < 0) {
                const int error = last_socket_error();
                if (error == WSAEINTR) {
                    continue;
                }
                TINYRPC_LOG_ERROR("WSAPoll failed: error=%d", error);
                running_.store(false, std::memory_order_release);
                return ErrorCode::SOCKET_IO_ERROR;
            }
            dispatched_.fetch_add(static_cast<std::uint64_t>(ready), std::memory_order_relaxed);
            if (ready > 0) {
                if ((fds[0].revents & (POLLRDNORM | POLLHUP | POLLERR)) != 0) {
                    drain_wakeup();
                }
                dispatch(fds);
            }
            fire_timers();
        }
        TINYRPC_LOG_DEBUG(
            "reactor stopped after %llu events",
            static_cast<unsigned long long>(dispatched_.load(std::memory_order_relaxed)));
        return make_ok();
    }

    void post(std::function<void()> task) override {
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            tasks_.push_back(std::move(task));
        }
        wake();
    }

    void stop() override {
        running_.store(false, std::memory_order_release);
        wake();
    }

    bool running() const noexcept override { return running_.load(std::memory_order_acquire); }

    std::uint64_t dispatched_event_count() const noexcept {
        return dispatched_.load(std::memory_order_relaxed);
    }

private:
    using Clock = std::chrono::steady_clock;

    struct Registration {
        EventHandler* handler = nullptr;
        EventMask events = EventMask::NONE;
        std::uint32_t latched = 0;
        std::uint64_t generation = 0;
    };

    struct TimerState {
        std::uint32_t interval_ms = 0;
        Clock::time_point deadline{};
    };

    static constexpr std::uint32_t LATCH_READ = 1U << 0;
    static constexpr std::uint32_t LATCH_WRITE = 1U << 1;
    static constexpr std::uint32_t LATCH_ERROR = 1U << 2;

    Expected<void> open_wake_pair() {
        const SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener == INVALID_SOCKET) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        FdGuard listener_guard(listener);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        // A loopback socket pair that only wakes the loop: it is a wake channel, not a
        // service listener, so it stays IPv4 whatever the server ends up serving.
        if (::bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        if (::listen(listener, 1) != 0) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        int address_length = static_cast<int>(sizeof(address));
        if (::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &address_length) != 0) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        const SOCKET writer = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (writer == INVALID_SOCKET) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        FdGuard writer_guard(writer);
        if (::connect(writer, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        const SOCKET reader = ::accept(listener, nullptr, nullptr);
        if (reader == INVALID_SOCKET) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        FdGuard reader_guard(reader);
        int nodelay = 1;
        (void)::setsockopt(writer, IPPROTO_TCP, TCP_NODELAY,
                           reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
        (void)::setsockopt(reader, IPPROTO_TCP, TCP_NODELAY,
                           reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
        if (!set_nonblocking(writer).has_value() || !set_nonblocking(reader).has_value()) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        wake_read_ = std::move(reader_guard);
        wake_write_ = std::move(writer_guard);
        return make_ok();
    }

    void wake() noexcept {
        if (!wake_write_.valid()) {
            return;
        }
        const char byte = 1;
        (void)::send(wake_write_.get(), &byte, 1, 0);
    }

    void drain_wakeup() {
        const ::tinyrpc::util::internal::BlockingForbiddenScope no_blocking;
        char scratch[128];
        for (;;) {
            const int received =
                ::recv(wake_read_.get(), scratch, static_cast<int>(sizeof(scratch)), 0);
            if (received <= 0) {
                break;
            }
        }
        std::deque<std::function<void()>> pending;
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            pending.swap(tasks_);
        }
        for (std::function<void()>& task : pending) {
            task();
        }
    }

    static bool wants_read(EventMask events) noexcept {
        return has_event(events, EventMask::READABLE) || has_event(events, EventMask::HANGUP);
    }

    static short to_poll_events(const Registration& registration) noexcept {
        short mask = 0;
        const bool edge = has_event(registration.events, EventMask::EDGE);
        if (wants_read(registration.events) &&
            !(edge && (registration.latched & LATCH_READ) != 0)) {
            mask = static_cast<short>(mask | POLLRDNORM);
        }
        if (has_event(registration.events, EventMask::WRITABLE) &&
            !(edge && (registration.latched & LATCH_WRITE) != 0)) {
            mask = static_cast<short>(mask | POLLWRNORM);
        }
        return mask;
    }

    static bool still_ready(NativeSocket fd, const Registration& registration,
                            short wanted) noexcept {
        if (wanted == 0) {
            return false;
        }
        WSAPOLLFD probe{};
        probe.fd = fd;
        probe.events = wanted;
        probe.revents = 0;
        if (::WSAPoll(&probe, 1, 0) <= 0) {
            return false;
        }
        const short revents = probe.revents;
        if ((revents & POLLWRNORM) != 0 && (wanted & POLLWRNORM) != 0) {
            return true;
        }
        if ((revents & POLLRDNORM) != 0 && (wanted & POLLRDNORM) != 0) {
            return true;
        }
        if ((revents & POLLHUP) != 0 && wants_read(registration.events)) {
            return true;
        }
        return (revents & (POLLERR | POLLNVAL)) != 0;
    }

    int compute_timeout_ms() const {
        int timeout = static_cast<int>(REACTOR_POLL_TIMEOUT_MS);
        const auto now = Clock::now();
        for (const auto& entry : timers_) {
            if (entry.second.deadline <= now) {
                return 0;
            }
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(entry.second.deadline - now);
            if (remaining.count() < timeout) {
                timeout = static_cast<int>(remaining.count());
            }
        }
        return timeout;
    }

    void latch_if_still_ready(NativeSocket fd, std::uint32_t bit, std::uint64_t generation) {
        const auto found = handlers_.find(fd);
        if (found == handlers_.end() || found->second.generation != generation) {
            return;
        }
        if (!has_event(found->second.events, EventMask::EDGE)) {
            return;
        }
        const short wanted =
            bit == LATCH_WRITE ? static_cast<short>(POLLWRNORM)
                               : (wants_read(found->second.events) ? static_cast<short>(POLLRDNORM)
                                                                   : static_cast<short>(0));
        if (still_ready(fd, found->second, wanted)) {
            found->second.latched |= bit;
        }
    }

    void dispatch(const std::vector<WSAPOLLFD>& fds) {
        const ::tinyrpc::util::internal::BlockingForbiddenScope no_blocking;
        for (std::size_t index = 1; index < fds.size(); ++index) {
            const WSAPOLLFD& item = fds[index];
            if (item.revents == 0) {
                continue;
            }
            auto found = handlers_.find(item.fd);
            if (found == handlers_.end()) {
                continue;
            }
            EventHandler* handler = found->second.handler;
            const short revents = item.revents;
            const bool edge = has_event(found->second.events, EventMask::EDGE);
            const bool read_wanted = wants_read(found->second.events);
            const bool hangup_error =
                (revents & POLLHUP) != 0 && !read_wanted && (revents & POLLRDNORM) == 0;
            if ((revents & (POLLERR | POLLNVAL)) != 0 || hangup_error) {
                if (edge && (found->second.latched & LATCH_ERROR) != 0) {
                    continue;
                }
                if (edge) {
                    found->second.latched |= LATCH_ERROR;
                }
                handler->handle_error();
                continue;
            }

            if ((revents & POLLWRNORM) != 0 &&
                !(edge && (found->second.latched & LATCH_WRITE) != 0)) {
                const std::uint64_t generation = found->second.generation;
                if (!handler->handle_write()) {
                    (void)remove(item.fd);
                    continue;
                }
                latch_if_still_ready(item.fd, LATCH_WRITE, generation);
                found = handlers_.find(item.fd);
                if (found == handlers_.end()) {
                    continue;
                }
                handler = found->second.handler;
            }

            const bool read_ready =
                (revents & POLLRDNORM) != 0 || (read_wanted && (revents & POLLHUP) != 0);
            if (read_ready && !(edge && (found->second.latched & LATCH_READ) != 0)) {
                const std::uint64_t generation = found->second.generation;
                if (!handler->handle_read()) {
                    (void)remove(item.fd);
                    continue;
                }
                if (edge) {
                    const auto updated = handlers_.find(item.fd);
                    if (updated != handlers_.end() &&
                        !has_event(updated->second.events, EventMask::READABLE)) {
                        latch_if_still_ready(item.fd, LATCH_READ, generation);
                    }
                }
            }
        }
    }

    void fire_timers() {
        const auto now = Clock::now();
        std::vector<EventHandler*> due;
        for (const auto& entry : timers_) {
            if (entry.second.deadline <= now) {
                due.push_back(entry.first);
            }
        }
        for (EventHandler* handler : due) {
            const auto found = timers_.find(handler);
            if (found == timers_.end()) {
                continue;
            }
            const auto interval = std::chrono::milliseconds(found->second.interval_ms);
            auto next = found->second.deadline + interval;
            if (next <= now) {
                next = now + interval;
            }
            found->second.deadline = next;
            if (!handler->handle_read()) {
                (void)timers_.erase(handler);
            }
        }
    }

    FdGuard wake_read_;
    FdGuard wake_write_;
    std::atomic<bool> running_{false};
    std::atomic<std::uint64_t> dispatched_{0};
    std::unordered_map<NativeSocket, Registration> handlers_;
    std::unordered_map<EventHandler*, TimerState> timers_;
    std::mutex tasks_mutex_;
    std::deque<std::function<void()>> tasks_;
};

}  // namespace tinyrpc::net::internal

#endif  // TINYRPC_IO_WINSOCK

#endif  // TINYRPC_NET_WINSOCK_POLL_REACTOR_HPP