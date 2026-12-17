#ifndef TINYRPC_NET_REACTOR_HPP
#define TINYRPC_NET_REACTOR_HPP

#include <cstdint>
#include <functional>

#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/socket_handle.hpp"

namespace tinyrpc {

class IoDriver;

// What a handler asks the reactor to watch for, spelled without any platform
// event constant so another backend can map the bits to its own readiness flags.
//
// READABLE already covers the peer's half-close (a read that returns zero),
// because every reader in the tree wants to notice that; HANGUP asks for the
// hang-up notification on its own, which is what a suspended reader keeps so a
// departing peer is still seen without waking the connection for data.
enum class EventMask : std::uint32_t {
    NONE = 0,
    READABLE = 1U << 0,
    WRITABLE = 1U << 1,
    EDGE = 1U << 2,
    HANGUP = 1U << 3,
};

constexpr std::uint32_t mask_bits(EventMask mask) noexcept {
    return static_cast<std::uint32_t>(mask);
}

constexpr EventMask operator|(EventMask lhs, EventMask rhs) noexcept {
    return static_cast<EventMask>(mask_bits(lhs) | mask_bits(rhs));
}

constexpr EventMask operator&(EventMask lhs, EventMask rhs) noexcept {
    return static_cast<EventMask>(mask_bits(lhs) & mask_bits(rhs));
}

constexpr bool has_event(EventMask mask, EventMask bit) noexcept {
    return (mask & bit) != EventMask::NONE;
}

// Callbacks invoked by the reactor on the IO thread.
//
// Returning false unregisters the descriptor from the reactor; the owner is then
// responsible for destroying the handler (and closing its socket). Handlers must
// not delete themselves from inside a callback.
class EventHandler {
public:
    virtual ~EventHandler() = default;

    virtual bool handle_read() = 0;

    virtual bool handle_write() = 0;

    virtual void handle_error() = 0;

    virtual NativeSocket fd() const = 0;
};

// Readiness loop contract shared by every backend.
//
// One reactor belongs to one IO thread: run() blocks until stop() and dispatches
// every ready handler. add() / modify() / remove() must be called on that thread;
// post() and stop() are thread-safe and wake the loop.
class Reactor {
public:
    Reactor(const Reactor&) = delete;
    Reactor& operator=(const Reactor&) = delete;

    virtual ~Reactor() = default;

    // Creates the descriptors the backend needs; idempotent.
    virtual Expected<void> open() = 0;

    virtual bool is_open() const noexcept = 0;

    // Registers fd with the given interests (readable, edge triggered by default).
    virtual Expected<void> add(NativeSocket fd, EventHandler* handler,
                               EventMask events = EventMask::READABLE | EventMask::EDGE) = 0;

    virtual Expected<void> modify(NativeSocket fd, EventMask events) = 0;

    virtual Expected<void> remove(NativeSocket fd) = 0;

    // Arms a periodic timer owned by the reactor itself. The handler's
    // handle_read() runs once per interval; descriptor-based reactors build a
    // timerfd around it and kqueue maps it to EVFILT_TIMER.
    virtual Expected<void> add_timer(EventHandler* handler, std::uint32_t interval_ms) = 0;

    // Disarms a timer previously passed to add_timer(). Idempotent.
    virtual void remove_timer(EventHandler* handler) = 0;

    // Blocks and dispatches until stop() is called.
    virtual Expected<void> run() = 0;

    // Thread-safe: queues a task to run on the reactor thread and wakes the loop.
    virtual void post(std::function<void()> task) = 0;

    // Thread-safe: asks the loop to leave run() and wakes it.
    virtual void stop() = 0;

    virtual bool running() const noexcept = 0;

    // Returns the IoDriver that carries the actual byte movement when the
    // reactor itself is a completion backend. Readiness reactors return null,
    // so callers keep wrapping them in ::tinyrpc::net::internal::ReactorIoDriver.
    virtual IoDriver* io_driver() noexcept { return nullptr; }

protected:
    Reactor() = default;
};

}  // namespace tinyrpc

#endif  // TINYRPC_NET_REACTOR_HPP