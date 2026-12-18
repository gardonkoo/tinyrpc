#ifndef TINYRPC_NET_KQUEUE_REACTOR_HPP
#define TINYRPC_NET_KQUEUE_REACTOR_HPP

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__) || \
    defined(__DragonFly__)

#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>

#include <fcntl.h>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <unordered_map>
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

// Single threaded kqueue reactor with edge triggered notifications.
//
// One reactor belongs to one IO thread: run() blocks on kevent() and dispatches
// every ready descriptor. add() / modify() / remove() must be called on that
// thread; post() and stop() are thread-safe and wake the loop through the
// Wakeup descriptor. Timers are native EVFILT_TIMER events.
class KqueueReactor : public Reactor {
public:
    KqueueReactor() = default;

    ~KqueueReactor() override = default;

    KqueueReactor(const KqueueReactor&) = delete;
    KqueueReactor& operator=(const KqueueReactor&) = delete;

    // Creates the kqueue instance and the internal wakeup descriptor; idempotent.
    Expected<void> open() override {
        if (kqueue_.valid()) {
            return make_ok();
        }
        const int queue_fd = ::kqueue();
        if (queue_fd < 0) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        kqueue_.reset(queue_fd);
        if (::fcntl(queue_fd, F_SETFD, FD_CLOEXEC) < 0) {
            kqueue_.reset();
            return ErrorCode::SOCKET_IO_ERROR;
        }

        if (!wake_.open()) {
            kqueue_.reset();
            return ErrorCode::SOCKET_IO_ERROR;
        }

        struct kevent wake_event {};
        EV_SET(&wake_event, static_cast<uintptr_t>(wake_.fd()), EVFILT_READ,
               static_cast<uint16_t>(EV_ADD | EV_CLEAR), 0, 0, nullptr);
        if (::kevent(kqueue_.get(), &wake_event, 1, nullptr, 0, nullptr) < 0) {
            wake_.reset();
            kqueue_.reset();
            return ErrorCode::SOCKET_IO_ERROR;
        }
        TINYRPC_LOG_DEBUG("reactor opened: kqueue_fd=%d wake_fd=%d", kqueue_.get(), wake_.fd());
        running_.store(true, std::memory_order_release);
        return make_ok();
    }

    bool is_open() const noexcept override { return kqueue_.valid() && wake_.valid(); }

    // Registers fd with the given interests (readable, edge triggered by default).
    Expected<void> add(int fd, EventHandler* handler,
                       EventMask events = EventMask::READABLE | EventMask::EDGE) override {
        if (!is_open() || fd < 0 || handler == nullptr) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (handlers_.find(fd) != handlers_.end()) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        if (!apply_filters(fd, handler, events)) {
            (void)delete_filter(fd, EVFILT_READ);
            (void)delete_filter(fd, EVFILT_WRITE);
            return ErrorCode::SOCKET_IO_ERROR;
        }
        handlers_.emplace(fd, handler);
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
        if (!apply_filters(fd, found->second, events)) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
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
        const bool read_removed = delete_filter(fd, EVFILT_READ);
        const bool write_removed = delete_filter(fd, EVFILT_WRITE);
        handlers_.erase(found);
        return read_removed && write_removed ? make_ok() : ErrorCode::SOCKET_IO_ERROR;
    }

    // Blocks and dispatches until stop() is called; returns SOCKET_IO_ERROR when
    // kevent() fails for a reason other than EINTR.
    Expected<void> run() override {
        if (!is_open()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        struct kevent events[REACTOR_MAX_EVENT_COUNT];
        timespec timeout{};
        timeout.tv_sec = static_cast<time_t>(REACTOR_POLL_TIMEOUT_MS / 1000U);
        timeout.tv_nsec = static_cast<long>(REACTOR_POLL_TIMEOUT_MS % 1000U) * 1000000L;
        while (running_.load(std::memory_order_acquire)) {
            const int ready = ::kevent(kqueue_.get(), nullptr, 0, events,
                                       static_cast<int>(REACTOR_MAX_EVENT_COUNT), &timeout);
            if (ready < 0) {
                if (errno == EINTR) {
                    continue;
                }
                TINYRPC_LOG_ERROR("kevent failed: errno=%d", errno);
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

    // Thread-safe: queues a task to run on the reactor thread and wakes the loop.
    void post(std::function<void()> task) override {
        {
            std::lock_guard<std::mutex> lock(tasks_mutex_);
            tasks_.push_back(std::move(task));
        }
        wake_.notify();
    }

    // Thread-safe: flips the running flag and wakes kevent().
    void stop() override {
        running_.store(false, std::memory_order_release);
        wake_.notify();
    }

    bool running() const noexcept override { return running_.load(std::memory_order_acquire); }

    Expected<void> add_timer(EventHandler* handler, std::uint32_t interval_ms) override {
        if (!is_open() || handler == nullptr || interval_ms == 0) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (timers_.find(handler) != timers_.end()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        const std::uintptr_t ident = next_timer_ident_++;
        struct kevent change {};
        EV_SET(&change, ident, EVFILT_TIMER, EV_ADD, 0, static_cast<intptr_t>(interval_ms),
               handler);
        if (::kevent(kqueue_.get(), &change, 1, nullptr, 0, nullptr) < 0) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        timers_.emplace(handler, ident);
        return make_ok();
    }

    void remove_timer(EventHandler* handler) override {
        const auto found = timers_.find(handler);
        if (found == timers_.end()) {
            return;
        }
        struct kevent change {};
        EV_SET(&change, found->second, EVFILT_TIMER, EV_DELETE, 0, 0, nullptr);
        (void)::kevent(kqueue_.get(), &change, 1, nullptr, 0, nullptr);
        timers_.erase(found);
    }

    int kqueue_fd() const noexcept { return kqueue_.get(); }

    std::uint64_t dispatched_event_count() const noexcept {
        return dispatched_.load(std::memory_order_relaxed);
    }

private:
    // Adds or removes one filter on fd; deleting an absent filter is not an error.
    bool set_filter(int fd, int16_t filter, bool enabled, std::uint16_t flags,
                    EventHandler* handler) {
        struct kevent change {};
        if (enabled) {
            EV_SET(&change, static_cast<uintptr_t>(fd), filter,
                   static_cast<uint16_t>(EV_ADD | flags), 0, 0, handler);
        } else {
            EV_SET(&change, static_cast<uintptr_t>(fd), filter, EV_DELETE, 0, 0, nullptr);
        }
        if (::kevent(kqueue_.get(), &change, 1, nullptr, 0, nullptr) == 0) {
            return true;
        }
        return !enabled && errno == ENOENT;
    }

    bool delete_filter(int fd, int16_t filter) { return set_filter(fd, filter, false, 0, nullptr); }

    bool apply_filters(int fd, EventHandler* handler, EventMask events) {
        const bool want_read =
            has_event(events, EventMask::READABLE) || has_event(events, EventMask::HANGUP);
        const bool want_write = has_event(events, EventMask::WRITABLE);
        const std::uint16_t flags = has_event(events, EventMask::EDGE) ? EV_CLEAR : 0;
        if (!set_filter(fd, EVFILT_READ, want_read, flags, handler)) {
            return false;
        }
        if (!set_filter(fd, EVFILT_WRITE, want_write, flags, handler)) {
            return false;
        }
        return true;
    }

    void drain_wakeup() {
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

    void dispatch(struct kevent* events, int count) {
        const ::tinyrpc::util::internal::BlockingForbiddenScope no_blocking;
        for (int index = 0; index < count; ++index) {
            const struct kevent& event = events[index];
            if (event.udata == nullptr) {
                drain_wakeup();
                continue;
            }
            auto* handler = static_cast<EventHandler*>(event.udata);
            if (event.filter == EVFILT_TIMER) {
                if (timers_.find(handler) == timers_.end()) {
                    continue;
                }
                if ((event.flags & EV_ERROR) != 0) {
                    handler->handle_error();
                    remove_timer(handler);
                    continue;
                }
                if (!handler->handle_read()) {
                    remove_timer(handler);
                }
                continue;
            }
            const int fd = static_cast<int>(event.ident);
            const auto found = handlers_.find(fd);
            if (found == handlers_.end() || found->second != handler) {
                continue;
            }
            if ((event.flags & EV_ERROR) != 0) {
                handler->handle_error();
                (void)remove(fd);
                continue;
            }
            bool keep = true;
            if (event.filter == EVFILT_WRITE) {
                keep = handler->handle_write();
            } else if (event.filter == EVFILT_READ) {
                keep = handler->handle_read();
            }
            if (!keep) {
                (void)remove(fd);
            }
        }
    }

    FdGuard kqueue_;
    Wakeup wake_;
    std::atomic<bool> running_{false};
    std::atomic<std::uint64_t> dispatched_{0};
    std::mutex tasks_mutex_;
    std::deque<std::function<void()>> tasks_;
    std::unordered_map<int, EventHandler*> handlers_;
    std::unordered_map<EventHandler*, std::uintptr_t> timers_;
    std::uintptr_t next_timer_ident_ = 1;
};

}  // namespace tinyrpc::net::internal

#endif  // Apple or BSD kqueue platform

#endif  // TINYRPC_NET_KQUEUE_REACTOR_HPP