#ifndef TINYRPC_NET_EVENT_LOOP_HPP
#define TINYRPC_NET_EVENT_LOOP_HPP

#include <chrono>
#include <cstdint>
#include <functional>

#include "tinyrpc/expected.hpp"

namespace tinyrpc::net::internal {

using TimerId = std::uint64_t;
inline constexpr TimerId INVALID_TIMER_ID = 0;

// Common event-loop lifecycle shared by every I/O backend.
//
// This layer owns loop control, cross-thread task posting and one-shot timers.
// Socket readiness and completion operations stay in the backend-specific driver
// interfaces because Reactor and IOCP have different event semantics.
class EventLoop {
public:
    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;

    virtual ~EventLoop() = default;

    // Creates the backend descriptors; idempotent.
    virtual Expected<void> open() = 0;

    // Blocks and dispatches until stop() is called.
    virtual Expected<void> run() = 0;

    // Thread-safe: asks run() to leave and wakes the loop.
    virtual void stop() noexcept = 0;

    virtual bool running() const noexcept = 0;

    // Thread-safe: queues a task to run on the loop thread.
    virtual void post(std::function<void()> task) = 0;

    // Arms a one-shot timer; returns INVALID_TIMER_ID when it cannot be armed.
    virtual TimerId schedule_after(std::chrono::milliseconds delay,
                                   std::function<void()> callback) = 0;

    // Disarms a timer previously returned by schedule_after(); idempotent.
    virtual void cancel_timer(TimerId id) = 0;

protected:
    EventLoop() = default;
};

}  // namespace tinyrpc::net::internal

#endif  // TINYRPC_NET_EVENT_LOOP_HPP