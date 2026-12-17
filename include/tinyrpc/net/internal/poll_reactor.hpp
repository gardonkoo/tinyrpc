#ifndef TINYRPC_NET_POLL_REACTOR_HPP
#define TINYRPC_NET_POLL_REACTOR_HPP

#include <poll.h>

#include <atomic>
#include <cerrno>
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
#include "tinyrpc/net/internal/wakeup.hpp"
#include "tinyrpc/net/reactor.hpp"
#include "tinyrpc/util/internal/blocking.hpp"

namespace tinyrpc::net::internal {

// Single threaded poll(2) reactor for POSIX systems without epoll or kqueue.
//
// poll() is level triggered. READABLE registrations therefore rely on handlers
// draining the descriptor to EAGAIN (or unregistering), because poll cannot tell
// old unread bytes from bytes that arrived after the callback. Write readiness
// and HANGUP-only registrations latch after a callback when a zero-timeout probe
// says the descriptor is still ready, and omit the latched bit from the next
// poll interest mask; modify() clears the latch when the handler re-arms so a
// suspended connection does not spin.
class PollReactor : public Reactor {
public:
    PollReactor() = default;

    ~PollReactor() override = default;

    PollReactor(const PollReactor&) = delete;
    PollReactor& operator=(const PollReactor&) = delete;

    // Creates the internal wakeup descriptor; idempotent.
    Expected<void> open() override {
        if (wake_.valid()) {
            return make_ok();
        }
        if (!wake_.open()) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        TINYRPC_LOG_DEBUG("reactor opened: poll wake_fd=%d", wake_.fd());
        running_.store(true, std::memory_order_release);
        return make_ok();
    }

    bool is_open() const noexcept override { return wake_.valid(); }

    Expected<void> add(int fd, EventHandler* handler,
                       EventMask events = EventMask::READABLE | EventMask::EDGE) override {
        if (!is_open() || fd < 0 || handler == nullptr) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (handlers_.find(fd) != handlers_.end()) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        handlers_.emplace(fd, Registration{handler, events, 0, 0});
        return make_ok();
    }

    Expected<void> modify(int fd, EventMask events) override {
        if (!is_open() || fd < 0) {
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

    Expected<void> remove(int fd) override {
        if (!is_open() || fd < 0) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        const auto found = handlers_.find(fd);
        if (found == handlers_.end()) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        handlers_.erase(found);
        return make_ok();
    }

    // Arms a periodic timer driven by the poll timeout. The handler's
    // handle_read() runs once per interval.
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

    // Blocks and dispatches until stop() is called; returns SOCKET_IO_ERROR when
    // poll() fails for a reason other than EINTR.
    Expected<void> run() override {
        if (!is_open()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        while (running_.load(std::memory_order_acquire)) {
            std::vector<pollfd> fds;
            fds.reserve(handlers_.size() + 1);
            pollfd wake_poll{};
            wake_poll.fd = wake_.fd();
            wake_poll.events = POLLIN;
            wake_poll.revents = 0;
            fds.push_back(wake_poll);
            for (const auto& entry : handlers_) {
                pollfd item{};
                item.fd = entry.first;
                item.events = to_poll_events(entry.second);
                item.revents = 0;
                fds.push_back(item);
            }

            const int ready =
                ::poll(fds.data(), static_cast<nfds_t>(fds.size()), compute_timeout_ms());
            if (ready < 0) {
                if (errno == EINTR) {
                    continue;
                }
                TINYRPC_LOG_ERROR("poll failed: errno=%d", errno);
                running_.store(false, std::memory_order_release);
                return ErrorCode::SOCKET_IO_ERROR;
            }
            dispatched_.fetch_add(static_cast<std::uint64_t>(ready), std::memory_order_relaxed);
            if (ready > 0) {
                if ((fds[0].revents & POLLIN) != 0) {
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

    // Thread-safe: queues a task to run on the reactor thread and wakes the loop.
    void post(std::function<void()> task) override {
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            tasks_.push_back(std::move(task));
        }
        wake_.notify();
    }

    // Thread-safe: flips the running flag and wakes poll().
    void stop() override {
        running_.store(false, std::memory_order_release);
        wake_.notify();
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

    static bool wants_read(EventMask events) noexcept {
        return has_event(events, EventMask::READABLE) || has_event(events, EventMask::HANGUP);
    }

    static short to_poll_events(const Registration& registration) noexcept {
        short mask = 0;
        const bool edge = has_event(registration.events, EventMask::EDGE);
        if (wants_read(registration.events) &&
            !(edge && (registration.latched & LATCH_READ) != 0)) {
            mask = static_cast<short>(mask | POLLIN);
        }
        if (has_event(registration.events, EventMask::WRITABLE) &&
            !(edge && (registration.latched & LATCH_WRITE) != 0)) {
            mask = static_cast<short>(mask | POLLOUT);
        }
        return mask;
    }

    static bool still_ready(int fd, const Registration& registration, short wanted) noexcept {
        if (wanted == 0) {
            return false;
        }
        pollfd probe{};
        probe.fd = fd;
        probe.events = wanted;
        probe.revents = 0;
        if (::poll(&probe, 1, 0) <= 0) {
            return false;
        }
        const short revents = probe.revents;
        if ((revents & POLLOUT) != 0 && (wanted & POLLOUT) != 0) {
            return true;
        }
        if ((revents & POLLIN) != 0 && (wanted & POLLIN) != 0) {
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

    void drain_wakeup() {
        // Posted tasks and event callbacks both run on the loop, so both are told not to park:
        // a task that sleeps out a retry backoff here would stop the connections this loop is
        // supposed to be serving.
        const ::tinyrpc::util::internal::BlockingForbiddenScope no_blocking;
        (void)wake_.drain();
        std::deque<std::function<void()>> pending;
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            pending.swap(tasks_);
        }
        for (std::function<void()>& task : pending) {
            task();
        }
    }

    void latch_if_still_ready(int fd, std::uint32_t bit, std::uint64_t generation) {
        const auto found = handlers_.find(fd);
        if (found == handlers_.end() || found->second.generation != generation) {
            return;
        }
        if (!has_event(found->second.events, EventMask::EDGE)) {
            return;
        }
        const short wanted = bit == LATCH_WRITE
                                 ? static_cast<short>(POLLOUT)
                                 : (wants_read(found->second.events) ? static_cast<short>(POLLIN)
                                                                     : static_cast<short>(0));
        if (still_ready(fd, found->second, wanted)) {
            found->second.latched |= bit;
        }
    }

    void dispatch(const std::vector<pollfd>& fds) {
        const ::tinyrpc::util::internal::BlockingForbiddenScope no_blocking;
        for (std::size_t index = 1; index < fds.size(); ++index) {
            const pollfd& item = fds[index];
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
                (revents & POLLHUP) != 0 && !read_wanted && (revents & POLLIN) == 0;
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

            if ((revents & POLLOUT) != 0 && !(edge && (found->second.latched & LATCH_WRITE) != 0)) {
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
                (revents & POLLIN) != 0 || (read_wanted && (revents & POLLHUP) != 0);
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

    Wakeup wake_;
    std::atomic<bool> running_{false};
    std::atomic<std::uint64_t> dispatched_{0};
    std::unordered_map<int, Registration> handlers_;
    std::unordered_map<EventHandler*, TimerState> timers_;
    std::mutex tasks_mutex_;
    std::deque<std::function<void()>> tasks_;
};

}  // namespace tinyrpc::net::internal

#endif  // TINYRPC_NET_POLL_REACTOR_HPP