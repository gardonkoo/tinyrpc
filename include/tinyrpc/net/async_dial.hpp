#ifndef TINYRPC_NET_ASYNC_DIAL_HPP
#define TINYRPC_NET_ASYNC_DIAL_HPP

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/io_driver.hpp"
#include "tinyrpc/net/reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc {

// Outbound connections started and settled by the event loop instead of a waiting thread.
//
// `dial_socket()` is the connect sequence every client in the tree uses today: it starts the
// handshake and waits for it in the calling thread. This is the other half of that seam. A
// caller hands over the addresses it wants tried and gets the connected socket back through a
// callback on the loop's thread; no thread is parked and no syscall blocks on the caller's side.
//
// The contract, stated instead of implied:
//
//  * Everything runs on the driver's thread. start(), expire() and cancel() call add() and
//    remove(), which the seam already requires to be loop-thread calls; a caller on another
//    thread reaches the loop through IoDriver::post().
//  * Addresses are tried in order, one at a time, and the first one that connects wins. A
//    refused or unreachable address moves on to the next one, and the last answer is reported.
//  * The clock belongs to the caller. `expire(now_ms)` takes the same monotonic millisecond
//    timestamp the owner's tick was given, exactly as TimerWheel does, and ends every dial
//    whose deadline has passed as CONNECTION_TIMEOUT. Nothing here arms a timer of its own: a
//    descriptor-based loop would pay one timer descriptor per dial for a deadline the owner
//    already ticks, and a dialer that hid that cost would make the bill invisible.
//  * The callback runs once, and never from inside a handler turn. A dial settles its last
//    address, ends the driver's turn for that descriptor, and finishes from a posted task, so
//    the next address is never registered from inside the turn of the one before it.
//  * cancel() ends a dial without calling its callback: the caller cancelled, so it already
//    knows, and a cancelled dial's socket is never handed out.
//  * Destroying the dialer ends every dial in flight the same way cancel() does. A driver
//    handler may still be queued for a descriptor at that moment, so the destructor belongs on
//    the loop's thread with the loop stopped (or after every dial has finished), which is the
//    same rule the servers' handlers live by.
class AsyncDial {
public:
    using DialId = std::uint64_t;

    // How one dial ended: either `socket` is valid, or `error` says why not. Never both.
    struct Outcome {
        FdGuard socket;
        // Why the dial ended without a socket: CONNECTION_TIMEOUT when the clock passed the
        // deadline, SOCKET_IO_ERROR when the last address refused, CONNECTION_CLOSED when the
        // peer closed during the handshake.
        ErrorCode error = ErrorCode::OK;
        // The platform error (errno or a WSA code) behind the last address that refused, 0 when
        // no socket call reported one. Carried out because an HTTP client tells refused from
        // unreachable apart by it and a readiness backend is the only layer that knows.
        int socket_error = 0;
        // How many addresses this dial actually tried.
        std::size_t attempts = 0;
    };

    using Callback = std::function<void(DialId, Outcome)>;

    explicit AsyncDial(IoDriver& driver) noexcept : driver_(&driver) {}
    ~AsyncDial();

    AsyncDial(const AsyncDial&) = delete;
    AsyncDial& operator=(const AsyncDial&) = delete;

    // Starts one dial. `deadline_ms` is an absolute point on the caller's clock, not a delay,
    // so the owner's tick needs no conversion. Answers INVALID_ARGUMENT without starting
    // anything when no address or no callback was given.
    Expected<DialId> start(std::vector<SocketAddress> addresses, std::uint64_t deadline_ms,
                           Callback on_done);

    // Ends every dial whose deadline is at or before now_ms as CONNECTION_TIMEOUT and returns
    // how many it ended.
    std::size_t expire(std::uint64_t now_ms);

    // Ends one dial without calling its callback. True when the id was still dialling.
    bool cancel(DialId id);

    // Dials still in flight.
    std::size_t pending() const noexcept { return dials_.size(); }

private:
    struct Attempt;

    // Whether an interrupted connect() is still in flight in the kernel.
    //
    // POSIX says yes: a non-blocking connect that a signal interrupts keeps running, and its
    // verdict arrives later as the socket turning writable and is read back from SO_ERROR, so
    // counting EINTR as a refusal would abandon an attempt the kernel is still making.
    //
    // Winsock says no: WSAEINTR carries no such promise, the handle's state after a cancelled
    // connect is undefined, and no completion is owed, so that address counts as tried and the
    // dial moves on to the next one.
    //
    // Keyed on the socket ABI rather than the host platform because a Cygwin build can speak
    // either one: its posix/poll backend keeps the POSIX rule, while its winpoll and IOCP
    // backends own Winsock handles and follow the Winsock rule.
#if defined(TINYRPC_IO_WINSOCK)
    static constexpr bool kConnectSurvivesInterrupt = false;
#else
    static constexpr bool kConnectSurvivesInterrupt = true;
#endif

    void defer(const std::shared_ptr<Attempt>& attempt);

    IoDriver* driver_;
    DialId next_id_ = 1;
    std::unordered_map<DialId, std::shared_ptr<Attempt>> dials_;
    // Dials that ended during the current turn. A reactor batch may already hold a
    // notification for their descriptor, so the object outlives its map entry by one turn and
    // is discarded the next time the dialer is touched.
    std::vector<std::shared_ptr<Attempt>> retired_;
};

// One dial: an address list, the descriptor currently being tried, and the verdict so far.
//
// It is also the descriptor's handler, because the wake-up that settles a connect arrives as a
// writability callback and nothing else in the tree owns that descriptor yet.
struct AsyncDial::Attempt final : EventHandler, std::enable_shared_from_this<Attempt> {
    AsyncDial* owner = nullptr;
    DialId id = 0;
    std::vector<SocketAddress> addresses;
    std::size_t next_address = 0;
    std::size_t tried = 0;
    std::uint64_t deadline_ms = 0;
    Callback on_done;
    FdGuard socket;
    // The descriptor is registered with the driver, so this object must remove it before the
    // socket is closed or handed out. Cleared when a handler turn hands the descriptor back.
    bool registered = false;
    // A step is already queued for this dial; a second notification in the same reactor turn is
    // the same news and is ignored.
    bool step_queued = false;
    // No further transition may run: the dial has ended, or it was cancelled.
    bool finished = false;
    bool delivered = false;
    // Verdict so far. WOULD_BLOCK stands for "nothing settled yet", which is the state a dial
    // is in until its first address answers.
    IoResult last = IoResult::status_only(IoStatus::WOULD_BLOCK);
    ErrorCode error = ErrorCode::OK;
    int socket_error = 0;

    NativeSocket fd() const override { return socket.get(); }

    bool handle_read() override;
    bool handle_write() override;
    void handle_error() override;

    void advance();
    void begin_next();
    void remember();
    void end(ErrorCode code);
    void expire_now();
    void finish(Outcome outcome);
    bool hand_over();
};

inline bool AsyncDial::Attempt::handle_write() {
    if (finished) {
        return false;
    }
    if (!step_queued) {
        last = owner->driver_->connect_settled(socket.get());
        if (last.would_block()) {
            // Still connecting; the driver keeps the registration and wakes us again.
            return true;
        }
        if (last.interrupted()) {
            last = IoResult::status_only(IoStatus::FAILED);
        }
    }
    return hand_over();
}

inline bool AsyncDial::Attempt::handle_read() {
    if (finished) {
        return false;
    }
    if (!step_queued) {
        // Nothing is readable before the handshake finishes. A readable descriptor here is the
        // peer giving up, but the driver still owns the verdict, so ask it first: a readiness
        // backend that reports both readable and error has the refusal in SO_ERROR.
        last = owner->driver_->connect_settled(socket.get());
        if (last.would_block() || last.interrupted()) {
            last = IoResult::status_only(IoStatus::PEER_CLOSED);
        }
    }
    return hand_over();
}

inline void AsyncDial::Attempt::handle_error() {
    if (finished || step_queued) {
        return;
    }
    // An error notification on a connecting descriptor is not "failed" by itself: on loopback a
    // refusal arrives as EPOLLERR and the reason is in SO_ERROR, which only the driver reads.
    last = owner->driver_->connect_settled(socket.get());
    if (last.would_block() || last.interrupted()) {
        last = IoResult::status_only(IoStatus::FAILED);
    }
    // A readiness backend does not unregister on an error notification, so the descriptor is
    // still the driver's; advance() removes it before closing it or handing it out.
    step_queued = true;
    owner->defer(shared_from_this());
}

// Ends this handler turn: the descriptor goes back to the driver either way, and the next step
// runs as a task rather than from inside the callback that decided it.
inline bool AsyncDial::Attempt::hand_over() {
    registered = false;
    if (!step_queued) {
        step_queued = true;
        owner->defer(shared_from_this());
    }
    return false;
}

inline void AsyncDial::Attempt::advance() {
    if (finished) {
        return;
    }
    owner->retired_.clear();
    step_queued = false;
    if (socket.valid()) {
        if (registered) {
            (void)owner->driver_->remove(socket.get());
            registered = false;
        }
        if (last.ok()) {
            // Same tuning connect_tcp() applies: request/response traffic is small and latency
            // bound, so Nagle has nothing to batch.
            (void)set_socket_option(socket.get(), IPPROTO_TCP, TCP_NODELAY, 1);
            Outcome outcome;
            outcome.socket = std::move(socket);
            outcome.attempts = tried;
            finish(std::move(outcome));
            return;
        }
        remember();
        socket.reset();
    }
    begin_next();
}

inline void AsyncDial::Attempt::begin_next() {
    while (next_address < addresses.size()) {
        const SocketAddress address = addresses[next_address++];
        Expected<FdGuard> created = create_tcp_socket(address.family());
        if (!created.has_value()) {
            last = IoResult::status_only(IoStatus::FAILED);
            error = created.error();
            socket_error = 0;
            continue;
        }
        socket = std::move(*created);
        ++tried;
        const Expected<void> armed = owner->driver_->add(socket.get(), this, EventMask::WRITABLE);
        if (!armed.has_value()) {
            last = IoResult::status_only(IoStatus::FAILED);
            error = armed.error();
            socket_error = 0;
            socket.reset();
            continue;
        }
        registered = true;
        const IoResult started = owner->driver_->connect(socket.get(), address);
        if (started.would_block() ||
            (started.interrupted() && AsyncDial::kConnectSurvivesInterrupt)) {
            // The connect is in flight in the kernel and the wake-up settles it: the verdict is
            // read, not re-issued. On an ABI where an interrupt ends the attempt instead, this
            // falls through and the address is counted as tried like any other refusal.
            return;
        }
        (void)owner->driver_->remove(socket.get());
        registered = false;
        if (started.ok()) {
            (void)set_socket_option(socket.get(), IPPROTO_TCP, TCP_NODELAY, 1);
            Outcome outcome;
            outcome.socket = std::move(socket);
            outcome.attempts = tried;
            finish(std::move(outcome));
            return;
        }
        last = started.interrupted() ? IoResult::status_only(IoStatus::FAILED) : started;
        remember();
        socket.reset();
    }
    end(error == ErrorCode::OK ? ErrorCode::SOCKET_IO_ERROR : error);
}

// Keeps the last address's answer, which is the one an exhausted list reports.
inline void AsyncDial::Attempt::remember() {
    socket_error = last.error;
    switch (last.status) {
        case IoStatus::PEER_CLOSED:
            error = ErrorCode::CONNECTION_CLOSED;
            break;
        case IoStatus::WOULD_BLOCK:
        case IoStatus::INTERRUPTED:
            error = ErrorCode::IO_ERROR;
            break;
        default:
            error = ErrorCode::SOCKET_IO_ERROR;
            break;
    }
}

inline void AsyncDial::Attempt::end(ErrorCode code) {
    Outcome outcome;
    outcome.error = code;
    outcome.socket_error = socket_error;
    outcome.attempts = tried;
    finish(std::move(outcome));
}

inline void AsyncDial::Attempt::expire_now() {
    if (finished || delivered) {
        return;
    }
    finished = true;
    if (registered) {
        (void)owner->driver_->remove(socket.get());
        registered = false;
    }
    socket.reset();
    Outcome outcome;
    outcome.error = ErrorCode::CONNECTION_TIMEOUT;
    outcome.attempts = tried;
    finish(std::move(outcome));
}

inline void AsyncDial::Attempt::finish(Outcome outcome) {
    if (delivered) {
        return;
    }
    delivered = true;
    finished = true;
    Callback callback = std::move(on_done);
    on_done = nullptr;
    // The object may be owned by the map entry alone -- expire() reaches a dial through that one
    // entry -- so the retirement list is fed before the entry goes: erasing first would drop the
    // last owner in the middle of this call and leave shared_from_this() nothing to look up.
    const std::shared_ptr<Attempt> keep_alive = shared_from_this();
    // The entry leaves the map here, but the object outlives the call by one turn: a reactor
    // batch that already holds a notification for the descriptor must not find it freed.
    owner->dials_.erase(id);
    owner->retired_.push_back(keep_alive);
    if (callback) {
        callback(id, std::move(outcome));
    }
}

inline AsyncDial::~AsyncDial() {
    for (auto& entry : dials_) {
        const std::shared_ptr<Attempt>& attempt = entry.second;
        attempt->finished = true;
        if (attempt->registered) {
            (void)driver_->remove(attempt->socket.get());
            attempt->registered = false;
        }
        attempt->socket.reset();
    }
    dials_.clear();
    retired_.clear();
}

inline Expected<AsyncDial::DialId> AsyncDial::start(std::vector<SocketAddress> addresses,
                                                    std::uint64_t deadline_ms, Callback on_done) {
    retired_.clear();
    if (addresses.empty() || !on_done) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    for (const SocketAddress& address : addresses) {
        if (address.length == 0) {
            return ErrorCode::INVALID_ARGUMENT;
        }
    }
    std::shared_ptr<Attempt> attempt = std::make_shared<Attempt>();
    attempt->owner = this;
    attempt->id = next_id_++;
    attempt->addresses = std::move(addresses);
    attempt->deadline_ms = deadline_ms;
    attempt->on_done = std::move(on_done);
    const DialId id = attempt->id;
    dials_.emplace(id, attempt);
    // The first connect runs as a task: start() may itself be called from a handler turn, and
    // nothing here should reach a callback before the caller has its id.
    attempt->step_queued = true;
    defer(attempt);
    return id;
}

inline std::size_t AsyncDial::expire(std::uint64_t now_ms) {
    retired_.clear();
    std::vector<DialId> due;
    due.reserve(dials_.size());
    for (const auto& entry : dials_) {
        if (!entry.second->finished && entry.second->deadline_ms <= now_ms) {
            due.push_back(entry.first);
        }
    }
    for (const DialId id : due) {
        const auto iterator = dials_.find(id);
        if (iterator == dials_.end() || iterator->second->finished) {
            continue;
        }
        // The entry is this object's only owner until expiry ends it, and ending it erases that
        // entry; the local copy is what keeps the member call it is running in alive.
        const std::shared_ptr<Attempt> attempt = iterator->second;
        attempt->expire_now();
    }
    return due.size();
}

inline bool AsyncDial::cancel(DialId id) {
    retired_.clear();
    const auto iterator = dials_.find(id);
    if (iterator == dials_.end()) {
        return false;
    }
    const std::shared_ptr<Attempt> attempt = iterator->second;
    if (attempt->finished) {
        return false;
    }
    attempt->finished = true;
    if (attempt->registered) {
        (void)driver_->remove(attempt->socket.get());
        attempt->registered = false;
    }
    attempt->socket.reset();
    dials_.erase(iterator);
    retired_.push_back(attempt);
    return true;
}

inline void AsyncDial::defer(const std::shared_ptr<Attempt>& attempt) {
    // The task holds the dial alive; the owner holds the map entry until the dial ends. The
    // capture is the attempt alone: `advance()` walks its own state, and clang treats a `this`
    // that nothing in the body reaches as a warning.
    driver_->post([attempt] { attempt->advance(); });
}

}  // namespace tinyrpc

#endif  // TINYRPC_NET_ASYNC_DIAL_HPP
