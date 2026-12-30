#ifndef TINYRPC_NET_EPOLL_REACTOR_HPP
#define TINYRPC_NET_EPOLL_REACTOR_HPP

#if defined(__linux__)

#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/internal/wakeup.hpp"
#include "tinyrpc/net/reactor.hpp"
#include "tinyrpc/util/fd_guard.hpp"
#include "tinyrpc/util/internal/blocking.hpp"

namespace tinyrpc::net::internal {

// Single threaded epoll reactor with edge triggered notifications.
//
// One reactor belongs to one IO thread: run() blocks on epoll_wait() and
// dispatches every ready descriptor. add() / modify() / remove() must be called
// on that thread; stop() is the only method safe to call from another thread,
// and it wakes the loop through a Wakeup descriptor.
class EpollReactor : public Reactor {
public:
    EpollReactor() = default;

    ~EpollReactor() override = default;

    EpollReactor(const EpollReactor&) = delete;
    EpollReactor& operator=(const EpollReactor&) = delete;

    // Creates the epoll instance and the internal wakeup descriptor; idempotent.
    Expected<void> open() override {
        if (epoll_.valid()) {
            return make_ok();
        }
        const int epoll_fd = ::epoll_create1(EPOLL_CLOEXEC);
        if (epoll_fd < 0) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        epoll_.reset(epoll_fd);

        if (!wake_.open()) {
            epoll_.reset();
            return ErrorCode::SOCKET_IO_ERROR;
        }

        epoll_event wake_event{};
        wake_event.events = EPOLLIN;
        wake_event.data.ptr = nullptr;
        if (::epoll_ctl(epoll_.get(), EPOLL_CTL_ADD, wake_.fd(), &wake_event) < 0) {
            wake_.reset();
            epoll_.reset();
            return ErrorCode::SOCKET_IO_ERROR;
        }
        TINYRPC_LOG_DEBUG("reactor opened: epoll_fd=%d wake_fd=%d", epoll_.get(), wake_.fd());
        // The running flag is armed here rather than in run(): a stop() that
        // lands before the thread enters run() must still win, otherwise the
        // loop would re-arm itself and never exit.
        running_.store(true, std::memory_order_release);
        return make_ok();
    }

    bool is_open() const noexcept override { return epoll_.valid() && wake_.valid(); }

    // Registers fd with the given interests (readable, edge triggered by default).
    Expected<void> add(int fd, EventHandler* handler,
                       EventMask events = EventMask::READABLE | EventMask::EDGE) override {
        if (!is_open() || fd < 0 || handler == nullptr) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        epoll_event event{};
        event.events = to_epoll_events(events);
        event.data.ptr = handler;
        if (::epoll_ctl(epoll_.get(), EPOLL_CTL_ADD, fd, &event) < 0) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        // EPOLL_CTL_MOD replaces the whole event, tag included, so the handler has to be
        // remembered here for modify() to put it back.
        const auto previous = handlers_.find(fd);
        if (previous != handlers_.end()) {
            registered_.erase(previous->second);
        }
        handlers_[fd] = handler;
        registered_.insert(handler);
        return make_ok();
    }

    Expected<void> modify(int fd, EventMask events) override {
        if (!is_open() || fd < 0) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        epoll_event event{};
        event.events = to_epoll_events(events);
        // Not "ignored by EPOLL_CTL_MOD": the control call replaces the tag as well, and a null
        // tag is what dispatch() reads as its own wakeup descriptor -- so a plain "modify the
        // interest" would unhook the handler and turn every later event on this fd into a
        // wakeup that never clears. A descriptor this reactor does not know keeps the old
        // answer: epoll_ctl reports it, and that is what the caller already handles.
        const auto known = handlers_.find(fd);
        event.data.ptr = known != handlers_.end() ? known->second : nullptr;
        if (::epoll_ctl(epoll_.get(), EPOLL_CTL_MOD, fd, &event) < 0) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        return make_ok();
    }

    Expected<void> remove(int fd) override {
        if (!is_open() || fd < 0) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        const int outcome = ::epoll_ctl(epoll_.get(), EPOLL_CTL_DEL, fd, nullptr);
        // The registry forgets the descriptor whether or not the kernel still knew it: an fd
        // this reactor no longer watches is one whose events must not reach anything, and a
        // control call that fails because the descriptor is already gone is exactly that case.
        const auto known = handlers_.find(fd);
        if (known != handlers_.end()) {
            registered_.erase(known->second);
            handlers_.erase(known);
        }
        if (outcome < 0) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        return make_ok();
    }

    // Arms a timerfd registered with the epoll instance and owned by it.
    Expected<void> add_timer(EventHandler* handler, std::uint32_t interval_ms) override {
        if (!is_open() || handler == nullptr || interval_ms == 0) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (timers_.find(handler) != timers_.end()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        const int fd = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (fd < 0) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        FdGuard timer(fd);
        itimerspec spec{};
        spec.it_interval.tv_sec = interval_ms / 1000U;
        spec.it_interval.tv_nsec = static_cast<long>(interval_ms % 1000U) * 1000000L;
        spec.it_value = spec.it_interval;
        if (::timerfd_settime(fd, 0, &spec, nullptr) < 0) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        epoll_event event{};
        event.events = EPOLLIN | EPOLLET;
        event.data.ptr = handler;
        if (::epoll_ctl(epoll_.get(), EPOLL_CTL_ADD, fd, &event) < 0) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        timers_.emplace(handler, std::move(timer));
        registered_.insert(handler);
        return make_ok();
    }

    void remove_timer(EventHandler* handler) override {
        const auto found = timers_.find(handler);
        if (found == timers_.end()) {
            return;
        }
        registered_.erase(handler);
        (void)::epoll_ctl(epoll_.get(), EPOLL_CTL_DEL, found->second.get(), nullptr);
        timers_.erase(found);
    }

    // Blocks and dispatches until stop() is called; returns SOCKET_IO_ERROR when
    // epoll_wait() fails for a reason other than EINTR.
    Expected<void> run() override {
        if (!is_open()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        epoll_event events[REACTOR_MAX_EVENT_COUNT];
        while (running_.load(std::memory_order_acquire)) {
            const int ready =
                ::epoll_wait(epoll_.get(), events, static_cast<int>(REACTOR_MAX_EVENT_COUNT),
                             static_cast<int>(REACTOR_POLL_TIMEOUT_MS));
            if (ready < 0) {
                if (errno == EINTR) {
                    continue;
                }
                TINYRPC_LOG_ERROR("epoll_wait failed: errno=%d", errno);
                running_.store(false, std::memory_order_release);
                return ErrorCode::SOCKET_IO_ERROR;
            }
            dispatch(events, ready);
            dispatched_.fetch_add(static_cast<std::uint64_t>(ready), std::memory_order_relaxed);
        }
        TINYRPC_LOG_DEBUG(
            "reactor stopped after %llu events",
            static_cast<unsigned long long>(dispatched_.load(std::memory_order_relaxed)));
        return make_ok();
    }

    // Thread-safe: queues a task to run on the reactor thread and wakes the
    // loop. Used to hand an accepted socket to a reactor that does not own the
    // listener.
    void post(std::function<void()> task) override {
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            tasks_.push_back(std::move(task));
        }
        wake_.notify();
    }

    // Thread-safe: flips the running flag and wakes epoll_wait().
    void stop() override {
        running_.store(false, std::memory_order_release);
        wake_.notify();
    }

    bool running() const noexcept override { return running_.load(std::memory_order_acquire); }

    int epoll_fd() const noexcept { return epoll_.get(); }

    std::uint64_t dispatched_event_count() const noexcept {
        return dispatched_.load(std::memory_order_relaxed);
    }

private:
    // Translates the portable interest bits into epoll's event constants.
    static std::uint32_t to_epoll_events(EventMask events) noexcept {
        std::uint32_t mask = 0;
        if (has_event(events, EventMask::READABLE)) {
            mask |= EPOLLIN | EPOLLRDHUP;
        }
        if (has_event(events, EventMask::WRITABLE)) {
            mask |= EPOLLOUT;
        }
        if (has_event(events, EventMask::EDGE)) {
            mask |= EPOLLET;
        }
        if (has_event(events, EventMask::HANGUP)) {
            mask |= EPOLLRDHUP;
        }
        return mask;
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

    void dispatch(epoll_event* events, int count) {
        const ::tinyrpc::util::internal::BlockingForbiddenScope no_blocking;
        for (int index = 0; index < count; ++index) {
            if (events[index].data.ptr == nullptr) {
                drain_wakeup();
                continue;
            }
            auto* handler = static_cast<EventHandler*>(events[index].data.ptr);
            // The batch is a snapshot taken before this loop ran its own tasks: a wakeup above
            // may have released an object whose descriptor (or timer) has left the reactor
            // since, and its tag is still in the array. Dispatching it would call into memory
            // the reactor no longer owns.
            if (registered_.find(handler) == registered_.end()) {
                continue;
            }
            const auto timer = timers_.find(handler);
            const bool is_timer = timer != timers_.end();
            if (is_timer) {
                std::uint64_t expirations = 0;
                while (::read(timer->second.get(), &expirations, sizeof(expirations)) > 0) {
                }
            }
            const std::uint32_t mask = events[index].events;
            if ((mask & (EPOLLERR | EPOLLHUP)) != 0) {
                handler->handle_error();
                if (is_timer) {
                    remove_timer(handler);
                }
                continue;
            }
            bool keep = true;
            if ((mask & EPOLLOUT) != 0) {
                keep = handler->handle_write();
            }
            if (keep && (mask & (EPOLLIN | EPOLLRDHUP)) != 0) {
                keep = handler->handle_read();
            }
            if (!keep) {
                if (is_timer) {
                    remove_timer(handler);
                } else {
                    (void)remove(handler->fd());
                }
            }
        }
    }

    FdGuard epoll_;
    // The handler behind every descriptor this reactor knows, so modify() can keep the epoll tag
    // pointing at it. Only descriptors registered through add() are here; timer descriptors carry
    // their handler in the tag alone and are never modified.
    std::unordered_map<int, EventHandler*> handlers_;
    // Every handler this reactor may dispatch to, descriptors and timers alike, keyed by the
    // tag an event carries. Checked against each event so a tag left behind by a removal cannot
    // reach an object that is already gone.
    std::unordered_set<EventHandler*> registered_;
    Wakeup wake_;
    std::atomic<bool> running_{false};
    std::atomic<std::uint64_t> dispatched_{0};
    std::mutex tasks_mutex_;
    std::deque<std::function<void()>> tasks_;
    std::unordered_map<EventHandler*, FdGuard> timers_;
};

}  // namespace tinyrpc::net::internal

#endif  // defined(__linux__)

#endif  // TINYRPC_NET_EPOLL_REACTOR_HPP