#ifndef TINYRPC_NET_INTERNAL_CLIENT_ENDPOINT_HPP
#define TINYRPC_NET_INTERNAL_CLIENT_ENDPOINT_HPP

// The loop and the one connection a synchronous HTTP client owns.
//
// `RpcChannel` keeps its loop and its connection inline because its state machine is a slot
// table; a client that speaks one request at a time needs far less of that, and two of them
// (HTTP/1.x and HTTP/2) need exactly the same far less. This is that shared part: the lazily
// started loop, the connect attempt, the write backlog handed over from the caller, the
// retirement rule for a connection that ends inside its own callback, and the completion
// counter a caller thread waits on.
//
// The contract, stated instead of implied:
//
//  * Every connect, write, read and close runs on the endpoint's own thread. The caller
//    thread only hands work over (`open()`, `send()`) and waits (`wait()`).
//  * `read()` is a loop-thread call and belongs to the owner's readable callback: it is what
//    that callback drains the socket with. Everything the owner decides from those bytes --
//    which stage of a protocol it is in -- stays in the owner.
//  * Bytes reach the socket through one of two doors, and which one an owner uses says what it
//    knows about them: `send()` takes whole units from the caller's thread, queues them and
//    slices whatever the socket takes; `write()` runs on the loop and answers what the
//    connection answered, for an owner whose unit of work has a record behind it.
//  * Handlers run on the loop's thread, never from inside `open()`, and never after
//    `on_endpoint_closed()`. A handler may close the endpoint from any callback; it must not
//    destroy it there, because the callback is still on the stack.
//  * The endpoint owns the attempt's clock: its tick calls `expire(now_ms)` on the connection,
//    which is what ends a name still being resolved, an address still being dialled or a
//    handshake still in progress. An owner with its own deadline (a response still arriving)
//    gets the same tick through `on_endpoint_tick()` and publishes the failure itself.
//  * `publish()` is how the loop says something the caller thread may be waiting for has
//    changed. `wait()` is bounded by the caller's deadline, and a caller on the loop's own
//    thread is refused rather than allowed to wait on itself.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/internal/client_connection.hpp"
#include "tinyrpc/net/internal/client_loop.hpp"
#include "tinyrpc/net/io_driver.hpp"
#include "tinyrpc/net/io_status.hpp"
#include "tinyrpc/net/resolver.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::net::internal {

class ClientEndpoint;

// What an endpoint's owner implements. Every method runs on the endpoint's thread.
class EndpointOwner {
public:
    virtual ~EndpointOwner() = default;

    // The stream is up: bytes may be sent and read from here on.
    virtual void on_endpoint_ready(ClientEndpoint& endpoint) = 0;

    // There are bytes, or the peer's end: drain with read() until it answers WOULD_BLOCK or
    // PEER_CLOSED.
    virtual void on_endpoint_readable(ClientEndpoint& endpoint) = 0;

    // The owner's own deadline check, on the endpoint's clock.
    virtual void on_endpoint_tick(ClientEndpoint& endpoint, std::uint64_t now_ms) = 0;

    // The attempt is over, once: connecting failed, the handshake was refused, the write side
    // broke, or the endpoint was closed from this side.
    virtual void on_endpoint_closed(ClientEndpoint& endpoint, ErrorCode reason) = 0;
};

class ClientEndpoint final : private ClientConnection::Handler {
public:
    using Clock = std::chrono::steady_clock;

    ClientEndpoint(EndpointOwner& owner, Resolver& answers, std::string host, std::uint16_t port)
        : owner_(owner), resolver_(&answers), host_(std::move(host)), port_(port) {}

    ClientEndpoint(const ClientEndpoint&) = delete;
    ClientEndpoint& operator=(const ClientEndpoint&) = delete;

    ~ClientEndpoint() override {
        close();
        if (loop_ != nullptr) {
            loop_->stop();
            loop_live_.store(nullptr, std::memory_order_release);
            loop_.reset();
        }
    }

    // Caller thread. Brings the loop up without starting an attempt: an owner whose first unit of
    // work is posted to the loop and only then decides to dial needs the loop before that
    // decision, and open() is the wrong door for it because an open() already on its way must not
    // be restarted. Idempotent, and the whole of what open() does before it hands the attempt over.
    Expected<void> start() {
        if (ensure_loop() == nullptr) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        return make_ok();
    }

    // Caller thread. Starts one attempt and returns as soon as it is handed to the loop: the
    // resolve, the dial and the handshake all complete there or at the deadline.
    Expected<void> open(tinyrpc::tls::Assembly tls, tinyrpc::tls::Custom custom,
                        std::uint32_t timeout_ms) {
        ClientLoop* loop = ensure_loop();
        if (loop == nullptr) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        // Numbered here, on the caller's thread, before the attempt is handed over: the number
        // this caller waits on cannot be one an earlier attempt already answered.
        const std::uint64_t attempt = attempt_.fetch_add(1, std::memory_order_acq_rel) + 1;
        last_attempt_ = attempt;
        std::string host = host_;
        const std::uint16_t port = port_;
        if (!loop->post([this, host = std::move(host), port, tls = std::move(tls),
                         custom = std::move(custom), timeout_ms, attempt]() mutable {
                start_on_loop(std::move(host), port, std::move(tls), std::move(custom), timeout_ms,
                              attempt);
            })) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        return make_ok();
    }

    // Caller thread, read right after open(): the attempt this caller is waiting on. A failure
    // is reported by attempt number rather than by a bare flag, so a reason left behind by an
    // attempt that ended earlier is never read as this one's.
    std::uint64_t attempt() const noexcept { return last_attempt_; }

    // The number of the most recent attempt that failed, 0 when none has. Read together with
    // close_reason() and socket_error(), which that attempt left behind.
    std::uint64_t failed_attempt() const noexcept {
        return failed_attempt_.load(std::memory_order_acquire);
    }

    // Caller thread. Hands bytes to the loop, which writes them in whatever slices the socket
    // takes. A successful return means the endpoint owns them, not that they left the socket.
    Expected<void> send(std::string bytes) {
        if (bytes.empty()) {
            return make_ok();
        }
        if (!connected()) {
            // The stream that would have carried them is gone or never came up. Saying so now
            // is better than queueing bytes nobody will write and letting the caller wait out
            // a read timeout for them.
            return ErrorCode::CONNECTION_CLOSED;
        }
        ClientLoop* loop = loop_live_.load(std::memory_order_acquire);
        if (loop == nullptr) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        {
            std::lock_guard<std::mutex> guard(outbox_mutex_);
            outbox_.push_back(std::move(bytes));
        }
        if (!loop->post([this]() { flush_on_loop(); })) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        return make_ok();
    }

    // Loop thread. The owner's readable callback drains the socket with this.
    IoResult read(MutableBufferView into) {
        if (connection_ == nullptr) {
            return IoResult::status_only(IoStatus::FAILED);
        }
        return connection_->read(into);
    }

    // Loop thread. One unit of work, written now, with the connection's own verdict: bytes that
    // would push its backlog past its bound come back RESOURCE_EXHAUSTED, and an attempt that
    // ended between the caller handing this over and this turn of the loop comes back
    // CONNECTION_CLOSED. `send()` is the other door on the same call -- it takes whole units from
    // the caller's thread and slices them, because an HTTP client has nothing riding on one
    // write's answer; an owner with a record behind each write (a request id waiting to be
    // answered) needs the answer here, so both doors stand on the same `ClientConnection::write`
    // rather than on a queue of their own.
    Expected<void> write(BufferView bytes) {
        if (connection_ == nullptr) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        return connection_->write(bytes);
    }

    // Loop thread: the owner has something for the waiting caller.
    void publish() noexcept {
        {
            std::lock_guard<std::mutex> guard(wait_mutex_);
            progress_.fetch_add(1, std::memory_order_release);
        }
        wait_cv_.notify_all();
    }

    std::uint64_t progress() const noexcept { return progress_.load(std::memory_order_acquire); }

    // Caller thread. True when the loop published something since `seen`; false at the deadline.
    bool wait(std::uint64_t seen, Clock::time_point deadline) {
        std::unique_lock<std::mutex> guard(wait_mutex_);
        return wait_cv_.wait_until(guard, deadline, [this, seen]() {
            return progress_.load(std::memory_order_acquire) != seen;
        });
    }

    // Loop thread, from the ready callback on: what the handshake settled on. Empty on a
    // plaintext connection, and empty until the connection is up -- the value is the record
    // layer's, which does not exist before then.
    std::string_view negotiated_protocol() const noexcept {
        return connection_ != nullptr ? connection_->negotiated_protocol() : std::string_view{};
    }

    bool in_loop() const noexcept {
        ClientLoop* loop = loop_live_.load(std::memory_order_acquire);
        return loop != nullptr && loop->in_loop();
    }

    // Whether the stream reached Connected and has not ended since. Read from any thread.
    bool connected() const noexcept {
        return ready_.load(std::memory_order_acquire) && !dead_.load(std::memory_order_acquire);
    }

    ErrorCode close_reason() const noexcept {
        return static_cast<ErrorCode>(close_reason_.load(std::memory_order_acquire));
    }

    ClientConnection::State state() const noexcept {
        return static_cast<ClientConnection::State>(state_.load(std::memory_order_acquire));
    }

    // Any thread. The teardown runs on the loop, inline when the caller already is the loop.
    void close() noexcept {
        ClientLoop* loop = loop_live_.load(std::memory_order_acquire);
        if (loop == nullptr) {
            return;
        }
        (void)loop->run_on_loop([this]() { release_on_loop(); });
    }

    // Any thread but the loop's own. Ends the loop and answers once its thread is gone, leaving
    // the endpoint unusable.
    //
    // An owner holding the endpoint behind a pointer has to call this before clearing that
    // pointer. The loop reads the pointer while it runs, so clearing it first races with a read
    // on the very thread this call joins -- and the reader would then be naming an endpoint its
    // last reference is already destroying. Stopping first, clearing second, closes that window.
    //
    // False when the caller is the loop thread: a thread cannot join itself, so such a caller
    // keeps the endpoint alive and leaves the destruction to whoever owns it.
    bool stop() noexcept {
        std::lock_guard<std::mutex> lock(loop_mutex_);
        if (loop_ == nullptr) {
            return true;
        }
        if (loop_->in_loop()) {
            return false;
        }
        // Nulled before the join so a concurrent post() from another thread is refused instead of
        // landing in a reactor that is being torn down.
        loop_live_.store(nullptr, std::memory_order_release);
        loop_->stop();
        loop_.reset();
        return true;
    }

    // Any thread. Runs `task` on the loop, in order with everything else the endpoint owns.
    // An owner keeps its own protocol state on the loop this way instead of inventing a
    // second ordering beside the one the loop already gives it.
    Expected<void> run(std::function<void()> task) {
        ClientLoop* loop = loop_live_.load(std::memory_order_acquire);
        if (loop == nullptr) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        if (!loop->post(std::move(task))) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        return make_ok();
    }

    // The socket error behind a failed connect, in the platform's own numbering (an errno or a
    // WSA code); 0 when the failure never reached a socket call. Kept after the connection is
    // retired so a caller can still tell a refused port from an unreachable host.
    int socket_error() const noexcept { return socket_error_.load(std::memory_order_acquire); }

    static std::uint64_t now_ms() noexcept { return ClientLoop::now_ms(); }

private:
    ClientLoop* ensure_loop() {
        std::lock_guard<std::mutex> lock(loop_mutex_);
        if (loop_ != nullptr) {
            return loop_.get();
        }
        auto loop = std::make_unique<ClientLoop>(*resolver_);
        loop->set_tick([this](std::uint64_t now) {
            if (connection_ != nullptr) {
                (void)connection_->expire(now);
            }
            owner_.on_endpoint_tick(*this, now);
        });
        const Expected<void> started = loop->start();
        if (!started) {
            return nullptr;
        }
        loop_live_.store(loop.get(), std::memory_order_release);
        loop_ = std::move(loop);
        return loop_.get();
    }

    // Loop thread.
    void start_on_loop(std::string host, std::uint16_t port, tinyrpc::tls::Assembly tls,
                       tinyrpc::tls::Custom custom, std::uint32_t timeout_ms,
                       std::uint64_t attempt) {
        ClientLoop* loop = loop_live_.load(std::memory_order_acquire);
        if (loop == nullptr) {
            return;
        }
        retire_on_loop();
        {
            std::lock_guard<std::mutex> guard(outbox_mutex_);
            outbox_.clear();
        }
        pending_.clear();
        pending_.shrink_to_fit();
        pending_offset_ = 0;
        ClientConnection::Target target;
        target.host = std::move(host);
        target.port = port;
        target.tls = std::move(tls);
        target.custom = std::move(custom);
        const std::uint64_t deadline = ClientLoop::now_ms() + timeout_ms;
        attempt_open_ = true;
        in_flight_ = attempt;
        // The attempt that starts now owns the states that describe an ending: whatever the
        // previous one left is not this one's.
        close_reason_.store(static_cast<int>(ErrorCode::OK), std::memory_order_release);
        socket_error_.store(0, std::memory_order_release);
        // The handler half is inherited privately, so the conversion to it happens here rather
        // than through make_unique: that helper is a free function and cannot name the private
        // base, while this assignment is written in a scope that can.
        // NOLINTNEXTLINE(modernize-make-unique)
        connection_ = std::unique_ptr<ClientConnection>(
            new ClientConnection(loop->driver(), *this, ++connection_ids_));
        dead_.store(false, std::memory_order_release);
        ready_.store(false, std::memory_order_release);
        const Expected<void> started = connection_->start(std::move(target), deadline);
        state_.store(static_cast<int>(connection_->state()), std::memory_order_release);
        if (!started) {
            fail_attempt(started.error());
            return;
        }
        publish();
    }

    // Loop thread. Writes what the caller handed over, in the order it was handed over, in slices
    // the connection's backlog can take: the connection refuses a write that would push it past
    // its bound, and a slice is how a frame larger than that bound still gets written. What is
    // left of a slice stays here -- with its offset -- until on_client_writable() says the socket
    // has room again.
    void flush_on_loop() {
        if (connection_ == nullptr || connection_->state() != ClientConnection::State::Connected) {
            return;
        }
        for (;;) {
            if (pending_offset_ >= pending_.size()) {
                std::lock_guard<std::mutex> guard(outbox_mutex_);
                if (outbox_.empty()) {
                    pending_.clear();
                    pending_.shrink_to_fit();
                    pending_offset_ = 0;
                    return;
                }
                // Moved, not copied: the caller handed this string over and will not look at it
                // again, and its reference would die with the next push anyway.
                pending_ = std::move(outbox_.front());
                outbox_.pop_front();
                pending_offset_ = 0;
            }
            const std::size_t room = CONNECTION_MAX_WRITE_BACKLOG_SIZE / 2;
            const std::size_t take = std::min(room, pending_.size() - pending_offset_);
            const Expected<void> written = connection_->write(
                BufferView(std::string_view(pending_).substr(pending_offset_, take)));
            if (!written) {
                if (written.error() == ErrorCode::RESOURCE_EXHAUSTED) {
                    // The socket is behind, not the frame wrong: keep the offset and come back
                    // when the connection says it has drained.
                    return;
                }
                pending_.clear();
                pending_offset_ = 0;
                fail_attempt(written.error());
                return;
            }
            pending_offset_ += take;
        }
    }

    // Loop thread. Ends the attempt and tells the owner once. The connection is unregistered
    // from the reactor before it is destroyed, and destroyed on a later turn of the loop
    // rather than from inside a callback that is still standing on it.
    void fail_attempt(ErrorCode reason) {
        const bool was_open = attempt_open_;
        attempt_open_ = false;
        if (connection_ != nullptr) {
            socket_error_.store(connection_->socket_error(), std::memory_order_release);
        }
        retire_on_loop();
        state_.store(static_cast<int>(ClientConnection::State::Closed), std::memory_order_release);
        ready_.store(false, std::memory_order_release);
        dead_.store(true, std::memory_order_release);
        close_reason_.store(static_cast<int>(reason), std::memory_order_release);
        if (was_open) {
            failed_attempt_.store(in_flight_, std::memory_order_release);
            owner_.on_endpoint_closed(*this, reason);
        }
        publish();
    }

    void retire_on_loop() {
        if (connection_ == nullptr) {
            return;
        }
        // The descriptor leaves the reactor before the object leaves this thread: a handler
        // destroyed while still registered stays a tag in epoll, and the next readable event is
        // dispatched to memory that no longer holds it.
        connection_->close();
        retired_.push_back(std::move(connection_));
        ClientLoop* loop = loop_live_.load(std::memory_order_acquire);
        if (loop == nullptr) {
            retired_.clear();
            return;
        }
        (void)loop->post([this]() { retired_.clear(); });
    }

    // Loop thread, through close(). Nothing here is standing on the connection's stack.
    void release_on_loop() {
        fail_attempt(ErrorCode::CONNECTION_CLOSED);
        {
            std::lock_guard<std::mutex> guard(outbox_mutex_);
            outbox_.clear();
        }
        pending_.clear();
        pending_offset_ = 0;
    }

    void on_client_connected(ClientConnection& connection) override {
        if (connection_ == nullptr || &connection != connection_.get()) {
            return;
        }
        state_.store(static_cast<int>(ClientConnection::State::Connected),
                     std::memory_order_release);
        ready_.store(true, std::memory_order_release);
        flush_on_loop();
        owner_.on_endpoint_ready(*this);
        publish();
    }

    void on_client_readable(ClientConnection& connection) override {
        if (connection_ == nullptr || &connection != connection_.get()) {
            return;
        }
        owner_.on_endpoint_readable(*this);
    }

    void on_client_writable(ClientConnection& connection) override {
        if (connection_ == nullptr || &connection != connection_.get()) {
            return;
        }
        flush_on_loop();
    }

    void on_client_closed(ClientConnection& connection, ErrorCode reason) override {
        if (connection_ == nullptr || &connection != connection_.get()) {
            return;
        }
        fail_attempt(reason);
    }

    EndpointOwner& owner_;
    Resolver* resolver_;
    std::string host_;
    std::uint16_t port_ = 0;

    std::mutex loop_mutex_;
    std::unique_ptr<ClientLoop> loop_;
    std::atomic<ClientLoop*> loop_live_{nullptr};
    std::unique_ptr<ClientConnection> connection_;
    std::vector<std::unique_ptr<ClientConnection>> retired_;
    std::uint32_t connection_ids_ = 0;
    bool attempt_open_ = false;
    // Attempt identity: `attempt_` is bumped by open() on the caller's thread, `last_attempt_`
    // remembers which number that caller holds, `in_flight_` (loop thread) is the attempt the
    // live connection belongs to, and `failed_attempt_` is the last one that ended without
    // reaching Connected -- stamped with `in_flight_`, so a teardown of an earlier attempt
    // cannot answer for a later one.
    std::atomic<std::uint64_t> attempt_{0};
    std::uint64_t last_attempt_ = 0;
    std::uint64_t in_flight_ = 0;
    std::atomic<std::uint64_t> failed_attempt_{0};

    std::mutex outbox_mutex_;
    std::deque<std::string> outbox_;
    // Loop-only: the chunk being written and how much of it the connection already took.
    std::string pending_;
    std::size_t pending_offset_ = 0;

    std::mutex wait_mutex_;
    std::condition_variable wait_cv_;
    std::atomic<std::uint64_t> progress_{0};

    std::atomic<bool> ready_{false};
    std::atomic<bool> dead_{false};
    std::atomic<int> state_{static_cast<int>(ClientConnection::State::Idle)};
    std::atomic<int> close_reason_{static_cast<int>(ErrorCode::OK)};
    std::atomic<int> socket_error_{0};
};

}  // namespace tinyrpc::net::internal

#endif  // TINYRPC_NET_INTERNAL_CLIENT_ENDPOINT_HPP
