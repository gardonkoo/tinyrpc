#ifndef TINYRPC_NET_IOCP_EVENT_LOOP_HPP
#define TINYRPC_NET_IOCP_EVENT_LOOP_HPP

#include "tinyrpc/net/internal/io_backend.hpp"

#if defined(TINYRPC_IO_IOCP)

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/internal/event_loop.hpp"
#include "tinyrpc/net/internal/iocp_completion.hpp"
#include "tinyrpc/net/internal/winsock.hpp"

namespace tinyrpc::net::internal {

// Completion-port based EventLoop. A single I/O completion port carries
// socket completions, posted tasks (via a reserved completion key with a null
// OVERLAPPED) and one-shot timers. Only loop control lives here; socket
// association and operation completion belong to IocpCompletionDriver.
class IocpEventLoop final : public EventLoop {
public:
    IocpEventLoop() = default;

    ~IocpEventLoop() override { close_port(); }

    IocpEventLoop(const IocpEventLoop&) = delete;
    IocpEventLoop& operator=(const IocpEventLoop&) = delete;

    Expected<void> open() override;
    Expected<void> run() override;
    void stop() noexcept override;
    bool running() const noexcept override { return running_.load(std::memory_order_acquire); }

    void post(std::function<void()> task) override;
    TimerId schedule_after(std::chrono::milliseconds delay,
                           std::function<void()> callback) override;
    void cancel_timer(TimerId id) override;

    bool is_open() const noexcept { return port_ != nullptr; }
    HANDLE native_handle() const noexcept { return port_; }

    void set_completion_sink(IocpCompletionSink* sink) noexcept { sink_ = sink; }

    void clear_completion_sink(const IocpCompletionSink* expected) noexcept {
        if (sink_ == expected) {
            sink_ = nullptr;
        }
    }

private:
    struct TimerEntry {
        TimerId id = INVALID_TIMER_ID;
        std::chrono::steady_clock::time_point deadline;
        std::function<void()> callback;
    };

    void wake() noexcept;
    void drain_internal();
    void fire_timers();
    DWORD next_timeout_ms() const;
    void close_port() noexcept;

    HANDLE port_ = nullptr;
    std::atomic<bool> running_{false};
    std::atomic<bool> wake_posted_{false};

    std::mutex tasks_mutex_;
    std::deque<std::function<void()>> tasks_;

    mutable std::mutex timers_mutex_;
    std::unordered_map<TimerId, TimerEntry> timers_;
    TimerId next_timer_id_ = 1;

    IocpCompletionSink* sink_ = nullptr;
};

inline Expected<void> IocpEventLoop::open() {
    if (port_ != nullptr) {
        return make_ok();
    }
    const Expected<void> winsock = ensure_winsock();
    if (!winsock) {
        return winsock;
    }
    port_ = ::CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 0);
    if (port_ == nullptr) {
        return ErrorCode::SOCKET_IO_ERROR;
    }
    wake_posted_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    return make_ok();
}

inline Expected<void> IocpEventLoop::run() {
    if (port_ == nullptr) {
        return ErrorCode::INVALID_ARGUMENT;
    }

    while (running_.load(std::memory_order_acquire)) {
        const DWORD timeout = next_timeout_ms();
        DWORD bytes = 0;
        ULONG_PTR key = 0;
        LPOVERLAPPED overlapped = nullptr;
        const BOOL ok = ::GetQueuedCompletionStatus(port_, &bytes, &key, &overlapped, timeout);
        if (!ok) {
            const DWORD error = ::GetLastError();
            if (error == WAIT_TIMEOUT) {
                fire_timers();
                continue;
            }
            if (overlapped == nullptr) {
                running_.store(false, std::memory_order_release);
                return ErrorCode::SOCKET_IO_ERROR;
            }
            if (key != static_cast<ULONG_PTR>(IOCP_INTERNAL_COMPLETION_KEY) && sink_ != nullptr) {
                IocpCompletionPacket packet;
                packet.completion_key = static_cast<std::uintptr_t>(key);
                packet.overlapped = overlapped;
                packet.bytes_transferred = 0;
                packet.error = static_cast<int>(error);
                sink_->on_iocp_completion(packet);
            }
            fire_timers();
            continue;
        }

        if (key == static_cast<ULONG_PTR>(IOCP_INTERNAL_COMPLETION_KEY) && overlapped == nullptr) {
            drain_internal();
        } else if (overlapped != nullptr && sink_ != nullptr) {
            IocpCompletionPacket packet;
            packet.completion_key = static_cast<std::uintptr_t>(key);
            packet.overlapped = overlapped;
            packet.bytes_transferred = static_cast<std::uint32_t>(bytes);
            packet.error = 0;
            sink_->on_iocp_completion(packet);
        }
        fire_timers();
    }
    return make_ok();
}

inline void IocpEventLoop::stop() noexcept {
    running_.store(false, std::memory_order_release);
    wake();
}

inline void IocpEventLoop::post(std::function<void()> task) {
    if (!task) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        tasks_.push_back(std::move(task));
    }
    wake();
}

inline TimerId IocpEventLoop::schedule_after(std::chrono::milliseconds delay,
                                             std::function<void()> callback) {
    if (port_ == nullptr || delay.count() <= 0 || !callback) {
        return INVALID_TIMER_ID;
    }

    TimerEntry entry;
    TimerId id = INVALID_TIMER_ID;
    {
        std::lock_guard<std::mutex> lock(timers_mutex_);
        id = next_timer_id_++;
        if (id == INVALID_TIMER_ID) {
            id = next_timer_id_++;
        }
        entry.id = id;
        entry.deadline = std::chrono::steady_clock::now() + delay;
        entry.callback = std::move(callback);
        timers_.emplace(id, std::move(entry));
    }
    wake();
    return id;
}

inline void IocpEventLoop::cancel_timer(TimerId id) {
    if (id == INVALID_TIMER_ID) {
        return;
    }
    bool erased = false;
    {
        std::lock_guard<std::mutex> lock(timers_mutex_);
        erased = timers_.erase(id) > 0;
    }
    if (erased) {
        wake();
    }
}

inline void IocpEventLoop::wake() noexcept {
    if (port_ == nullptr) {
        return;
    }
    if (!wake_posted_.exchange(true, std::memory_order_acq_rel)) {
        if (::PostQueuedCompletionStatus(
                port_, 0, static_cast<ULONG_PTR>(IOCP_INTERNAL_COMPLETION_KEY), nullptr) == FALSE) {
            wake_posted_.store(false, std::memory_order_release);
        }
    }
}

inline void IocpEventLoop::drain_internal() {
    wake_posted_.store(false, std::memory_order_release);
    std::deque<std::function<void()>> pending;
    {
        std::lock_guard<std::mutex> lock(tasks_mutex_);
        pending.swap(tasks_);
    }
    for (auto& task : pending) {
        if (task) {
            task();
        }
    }
}

inline void IocpEventLoop::fire_timers() {
    std::vector<std::function<void()>> due;
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(timers_mutex_);
        for (auto it = timers_.begin(); it != timers_.end();) {
            if (it->second.deadline <= now) {
                due.push_back(std::move(it->second.callback));
                it = timers_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& callback : due) {
        if (callback) {
            callback();
        }
    }
}

inline DWORD IocpEventLoop::next_timeout_ms() const {
    auto earliest = std::chrono::steady_clock::time_point::max();
    {
        std::lock_guard<std::mutex> lock(timers_mutex_);
        if (timers_.empty()) {
            return INFINITE;
        }
        for (const auto& entry : timers_) {
            if (entry.second.deadline < earliest) {
                earliest = entry.second.deadline;
            }
        }
    }

    const auto now = std::chrono::steady_clock::now();
    if (earliest <= now) {
        return 0;
    }
    const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(earliest - now).count();
    if (remaining <= 0) {
        return 0;
    }
    const auto max_timeout = static_cast<long long>(std::numeric_limits<DWORD>::max()) - 1;
    if (remaining > max_timeout) {
        return static_cast<DWORD>(max_timeout);
    }
    return static_cast<DWORD>(remaining);
}

inline void IocpEventLoop::close_port() noexcept {
    running_.store(false, std::memory_order_release);
    if (port_ != nullptr) {
        (void)::CloseHandle(port_);
        port_ = nullptr;
    }
}

}  // namespace tinyrpc::net::internal

#endif  // TINYRPC_IO_IOCP

#endif  // TINYRPC_NET_IOCP_EVENT_LOOP_HPP