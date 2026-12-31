#ifndef TINYRPC_NET_INTERNAL_CLIENT_CONNECTION_HPP
#define TINYRPC_NET_INTERNAL_CLIENT_CONNECTION_HPP

// One outbound stream whose whole life -- name resolution, address attempts, the TLS handshake,
// and then reads and writes -- is driven by the event loop.
//
// The pieces it is built from already exist and keep their own contracts: AsyncLookup resolves a
// name on a worker and posts the answer back, AsyncDial tries the addresses one at a time without
// parking a thread, and Transport (TlsTransport included) advances a record layer through
// ordinary reads and writes. What this class adds is the sequence -- resolve, wire TLS from what
// was resolved, dial, handshake -- and the interest bookkeeping that goes with each stage, so
// that no client of it ever blocks the loop or resolves a name on it.
//
// The contract, stated instead of implied:
//
//  * Everything runs on the driver's thread. start(), read(), write(), set_read_paused(),
//    expire() and close() are loop-thread calls; a caller on another thread reaches the loop
//    through IoDriver::post(). One object is one connect attempt: start() answers
//    INVALID_ARGUMENT after the first successful call, and once Closed the connection stays
//    Closed.
//  * No call waits and no call resolves a name. The association check TLS needs is decided from
//    answers AsyncLookup produced off the loop, handed to resolve_tls as a tls::Association, so
//    resolve_tls makes no blocking call on this thread.
//  * Handlers run on the loop's thread, never from inside start(), and never after close(). A
//    handler may close() the connection from any callback; it must not destroy the object there,
//    because the callback is still on the stack -- it drops the object from a posted task, the
//    same rule AsyncDial keeps for its attempts.
//  * The clock belongs to the owner. There is no timer here: the owner's tick calls
//    expire(now_ms) for each live connection, and every stage a deadline governs -- resolving,
//    dialing, the TLS handshake -- ends as CONNECTION_TIMEOUT once it passes. After Connected the
//    deadline is no longer this object's business.
//  * The handler reads the socket itself, through read(), and decides when to stop;
//    set_read_paused() is how it pushes back on the peer. Writes go through write(): the backlog
//    keeps what the socket would not take yet, is bounded by Target::max_write_backlog, and
//    on_client_writable() fires once when a backlog that was held drains completely.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/async_dial.hpp"
#include "tinyrpc/net/internal/async_lookup.hpp"
#include "tinyrpc/net/io_driver.hpp"
#include "tinyrpc/net/resolver.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/net/tls/resolve.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::net::internal {

class ClientConnection;

// What a set of client connections shares on the loop's thread: one lookup table and one dialer
// per owner (a channel, an HTTP client), not one per connection. Creating one starts
// AsyncLookup's workers, so it belongs on the loop's thread and is destroyed there before the
// loop stops -- the same rule every other owner of that pool keeps.
class ClientDriver {
public:
    ClientDriver(IoDriver& io, Resolver& answers, AsyncLookup::LookupFn lookup = nullptr)
        : io_(&io), lookup_(io, answers, std::move(lookup)), dialer_(io) {}

    ClientDriver(const ClientDriver&) = delete;
    ClientDriver& operator=(const ClientDriver&) = delete;

    IoDriver& io() noexcept { return *io_; }
    AsyncLookup& lookup() noexcept { return lookup_; }
    AsyncDial& dialer() noexcept { return dialer_; }

private:
    IoDriver* io_;
    AsyncLookup lookup_;
    AsyncDial dialer_;
};

class ClientConnection final : public EventHandler {
public:
    enum class State { Idle, Resolving, Dialing, Handshaking, Connected, Closed };

    // What the caller asks to reach and which record layer, if any, governs the stream. `tls` is
    // one snapshot taken at start() and kept for the whole attempt: a reload mid-connect must not
    // let one connection resolve its association against one configuration and handshake with
    // the next.
    struct Target {
        std::string host;  // a name or an address literal
        std::uint16_t port = 0;
        tls::Assembly tls;
        tls::Custom custom;
        std::size_t max_write_backlog = CONNECTION_MAX_WRITE_BACKLOG_SIZE;
    };

    class Handler {
    public:
        virtual ~Handler() = default;

        // The handshake finished (or there was none): bytes may flow. write() and read() are
        // legal from here on.
        virtual void on_client_connected(ClientConnection& connection) = 0;

        // The socket has bytes or the peer's end; drain with read() until it answers
        // WOULD_BLOCK or PEER_CLOSED.
        virtual void on_client_readable(ClientConnection& connection) = 0;

        // A backlog the connection had to hold has drained completely: write() will now hand
        // what the socket takes straight to it.
        virtual void on_client_writable(ClientConnection& connection) { (void)connection; }

        // The connection ended without the handler closing it: refused, timed out, dropped by the
        // peer, or broken. The object is Closed when this runs and stays Closed.
        virtual void on_client_closed(ClientConnection& connection, ErrorCode reason) = 0;
    };

    ClientConnection(ClientDriver& driver, Handler& handler, std::uint64_t id = 0) noexcept
        : driver_(&driver), handler_(&handler), id_(id) {}

    ~ClientConnection() override { close(); }

    ClientConnection(const ClientConnection&) = delete;
    ClientConnection& operator=(const ClientConnection&) = delete;

    std::uint64_t id() const noexcept { return id_; }
    State state() const noexcept { return state_; }

    // Why the connection reached Closed: OK when the handler closed it itself, otherwise the
    // error that ended it.
    ErrorCode close_reason() const noexcept { return close_reason_; }

    // The platform error (errno or a WSA code) behind a failed dial, 0 when none was reported:
    // what tells a refused port from an unreachable network.
    int socket_error() const noexcept { return socket_error_; }

    std::uint64_t deadline_ms() const noexcept { return deadline_ms_; }

    std::size_t pending_write() const noexcept { return write_.size(); }

    std::string_view negotiated_protocol() const noexcept {
        return transport_ != nullptr ? transport_->negotiated_protocol() : std::string_view{};
    }

    // Begins the connect sequence. Nothing here waits: the call returns after the first lookup is
    // queued, and every later step arrives as a handler callback.
    Expected<void> start(Target target, std::uint64_t deadline_ms) {
        if (state_ != State::Idle) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (target.host.empty() || target.port == 0) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        host_ = std::move(target.host);
        port_ = target.port;
        deadline_ms_ = deadline_ms;
        max_write_backlog_ = target.max_write_backlog;
        snapshot_ = target.tls.snapshot();
        session_store_ = target.tls.client_store();
        custom_ = std::move(target.custom);

        // The configuration that names a different peer than it dials needs that name resolved
        // too, so the association check can be answered from the two sets afterwards. The rule
        // for "needs it" lives in resolve.hpp; this asks, it does not restate it.
        const std::string_view named =
            tls::association_name(*snapshot_, tls::Endpoint::connect(host_));
        if (!named.empty()) {
            target_name_.assign(named);
        }

        state_ = State::Resolving;
        const Expected<AsyncLookup::RequestId> asked = driver_->lookup().start(
            host_, port_, [this](AsyncLookup::RequestId, Expected<EndpointSet> answer) {
                on_looked_up(true, std::move(answer));
            });
        if (!asked) {
            state_ = State::Idle;
            return asked.error();
        }
        dial_request_ = asked.value();
        ++pending_lookups_;
        if (!target_name_.empty()) {
            const Expected<AsyncLookup::RequestId> peer = driver_->lookup().start(
                target_name_, port_, [this](AsyncLookup::RequestId, Expected<EndpointSet> answer) {
                    on_looked_up(false, std::move(answer));
                });
            if (!peer) {
                (void)driver_->lookup().cancel(dial_request_);
                dial_request_ = 0;
                pending_lookups_ = 0;
                state_ = State::Idle;
                return peer.error();
            }
            named_request_ = peer.value();
            ++pending_lookups_;
        }
        return make_ok();
    }

    // Hands the handler whatever already arrived. Serves the plaintext the handshake's last read
    // brought back before touching the socket, so no byte is lost at the transition.
    IoResult read(MutableBufferView destination) {
        if (state_ != State::Connected || transport_ == nullptr) {
            return IoResult::status_only(IoStatus::WOULD_BLOCK);
        }
        if (!early_.empty()) {
            const std::size_t moved = std::min(early_.size(), destination.size());
            if (moved == 0) {
                return IoResult::status_only(IoStatus::WOULD_BLOCK);
            }
            std::memcpy(destination.data(), early_.view().data(), moved);
            early_.consume(moved);
            return IoResult::success(static_cast<std::ptrdiff_t>(moved));
        }
        const IoResult got = driver_->io().read(*transport_, destination);
        if (got.peer_closed()) {
            // The peer's FIN, seen by the one call that would have read its bytes. Remembered so
            // handle_error() can tell a close apart from a reset without reading again.
            read_saw_eof_ = true;
        }
        return got;
    }

    // Queues bytes and pushes as much as the socket takes. Returns OK when the bytes are accepted
    // into the connection -- they are on the wire or in the bounded backlog, and a held backlog is
    // reported through on_client_writable(); RESOURCE_EXHAUSTED when the bound would be exceeded.
    Expected<void> write(BufferView bytes) {
        if (state_ == State::Closed) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        if (state_ != State::Connected || transport_ == nullptr) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (bytes.empty()) {
            return make_ok();
        }
        if (write_.size() + bytes.size() > max_write_backlog_) {
            TINYRPC_LOG_WARN("client connection %llu write backlog limit reached (%zu)",
                             static_cast<unsigned long long>(id_), max_write_backlog_);
            return ErrorCode::RESOURCE_EXHAUSTED;
        }
        write_.append(bytes);
        flush_writes();
        if (state_ == State::Closed) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        return make_ok();
    }

    // Suspends readable events so a handler that cannot consume right now pushes back on the peer
    // through TCP instead of through its own memory. Resuming re-arms edge detection, so bytes
    // that arrived while paused are reported again.
    Expected<void> set_read_paused(bool paused) {
        if (state_ != State::Connected || transport_ == nullptr) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (read_paused_ == paused) {
            return make_ok();
        }
        const bool previous = read_paused_;
        read_paused_ = paused;
        const Expected<void> updated = driver_->io().modify(transport_->fd(), interest_mask());
        if (!updated) {
            read_paused_ = previous;
            return updated.error();
        }
        // Bytes the handshake had already taken off the socket were held back with the rest while
        // reading was paused; resuming is what makes them the handler's.
        if (!read_paused_ && state_ == State::Connected && !early_.empty()) {
            handler_->on_client_readable(*this);
        }
        return make_ok();
    }

    // The owner's tick: ends a connect stage that has run past its deadline, and moves output a
    // record layer still owes. True when this call ended the connection. Connected is never
    // expired from here -- the deadline covers reaching a peer, not using one.
    bool expire(std::uint64_t now_ms) {
        if (state_ == State::Connected && transport_ != nullptr &&
            transport_->pending_output() != 0) {
            // A completion backend has no writability to arm. Interest in the writable case is a
            // request for a wake-up the completion port never sends, because nothing there is
            // edge-triggered -- so a record the socket would not take on the write path, which is
            // what a record layer reports when it hands back fewer bytes than it was given, would
            // sit in the record layer until the request deadline. It is moved here instead, on
            // the tick the owner is already running, until the socket takes it.
            flush_writes();
            if (state_ == State::Closed) {
                return true;
            }
        }
        if (state_ == State::Idle || state_ == State::Closed || state_ == State::Connected) {
            return false;
        }
        if (now_ms < deadline_ms_) {
            return false;
        }
        fail(ErrorCode::CONNECTION_TIMEOUT);
        return true;
    }

    // Silent, idempotent close: the caller already knows, so no handler callback runs. Cancels a
    // lookup or dial still in flight, so neither can call back into a closed connection.
    void close() noexcept {
        if (state_ == State::Closed) {
            return;
        }
        release();
        state_ = State::Closed;
        close_reason_ = ErrorCode::OK;
    }

private:
    static constexpr std::size_t kHandshakeScratch = 4096;

    NativeSocket fd() const override {
        return transport_ != nullptr ? transport_->fd() : INVALID_NATIVE_SOCKET;
    }

    bool handle_read() override {
        if (state_ == State::Handshaking) {
            pump_handshake();
        } else if (state_ == State::Connected && !read_paused_) {
            // A readable event can already be queued in the batch that carried the pause request,
            // so the interest mask alone does not keep these bytes back: the handler asked for
            // them to stay on the socket, and resuming re-arms edge detection to report them.
            handler_->on_client_readable(*this);
        }
        // close() unregisters the descriptor itself, so the driver is never asked to remove it a
        // second time and `true` is the right answer whatever happened.
        return true;
    }

    bool handle_write() override {
        if (state_ == State::Handshaking) {
            pump_handshake();
        } else if (state_ == State::Connected) {
            flush_writes();
        }
        return true;
    }

    void handle_error() override {
        if (state_ == State::Closed) {
            return;
        }
        // A notification that the socket is done can arrive in the same wakeup as bytes nobody has
        // read yet: a peer that answers and closes in one breath is exactly that. Let the handler
        // take what is already in the buffer before the descriptor that carried it goes away,
        // otherwise a complete answer is dropped together with the socket.
        if (state_ == State::Connected && !read_paused_) {
            handler_->on_client_readable(*this);
            if (state_ == State::Closed) {
                return;  // the handler closed the connection itself, which is its own decision
            }
        }
        // What the drain saw decides the reason: a peer's FIN is a close, and anything else the
        // readiness backend called an error is a reset or a socket the kernel gave up on.
        fail(read_saw_eof_ ? ErrorCode::CONNECTION_CLOSED : ErrorCode::SOCKET_IO_ERROR);
    }

    // Frees everything the attempt holds. Cancelling matters: without it a queued lookup or dial
    // step would call back into an object that has already moved on.
    void release() noexcept {
        if (state_ == State::Resolving) {
            if (dial_request_ != 0) {
                (void)driver_->lookup().cancel(dial_request_);
                dial_request_ = 0;
            }
            if (named_request_ != 0) {
                (void)driver_->lookup().cancel(named_request_);
                named_request_ = 0;
            }
            pending_lookups_ = 0;
        }
        if (state_ == State::Dialing && dial_id_ != 0) {
            (void)driver_->dialer().cancel(dial_id_);
            dial_id_ = 0;
        }
        if (transport_ != nullptr) {
            if (is_valid_native_socket(transport_->fd())) {
                (void)driver_->io().remove(transport_->fd());
            }
            transport_.reset();
        }
        write_.clear();
        early_.clear();
        factory_.reset();
    }

    // Ends the connection with a reason and tells the handler once. Closed is set before the
    // callback, so anything the handler asks about state sees the truth.
    void fail(ErrorCode reason) {
        if (state_ == State::Closed) {
            return;
        }
        release();
        state_ = State::Closed;
        close_reason_ = reason == ErrorCode::OK ? ErrorCode::INTERNAL_ERROR : reason;
        handler_->on_client_closed(*this, close_reason_);
    }

    void on_looked_up(bool for_dial, Expected<EndpointSet> answer) {
        if (state_ != State::Resolving) {
            return;
        }
        --pending_lookups_;
        if (answer.has_value()) {
            if (for_dial) {
                dialed_ = std::move(answer.value());
            } else {
                named_ = std::move(answer.value());
            }
        } else if (lookup_error_ == ErrorCode::OK) {
            lookup_error_ = answer.error();
        }
        if (pending_lookups_ != 0) {
            return;
        }
        dial_request_ = 0;
        named_request_ = 0;
        if (lookup_error_ != ErrorCode::OK) {
            fail(lookup_error_);
            return;
        }

        std::vector<SocketAddress> addresses;
        addresses.reserve(dialed_.size());
        for (const ::tinyrpc::Endpoint& endpoint : dialed_) {
            const Expected<SocketAddress> address =
                make_socket_address(endpoint.address, endpoint.port);
            if (address.has_value()) {
                addresses.push_back(address.value());
            }
        }
        if (addresses.empty()) {
            fail(ErrorCode::ADDRESS_INVALID);
            return;
        }

        // Nothing resolves from here on: the association is decided from the two sets the loop
        // already holds, so this answers without a blocking call on the loop's thread.
        tls::Association association;
        if (!target_name_.empty()) {
            association.dialed = dialed_;
            association.named = named_;
        }
        const Expected<std::shared_ptr<const tls::Factory>> wired =
            tls::resolve_tls(snapshot_, custom_, tls::Endpoint::connect(host_, port_),
                             target_name_.empty() ? nullptr : &association, session_store_);
        if (!wired) {
            fail(wired.error());
            return;
        }
        factory_ = wired.value();

        state_ = State::Dialing;
        const Expected<AsyncDial::DialId> started =
            driver_->dialer().start(std::move(addresses), deadline_ms_,
                                    [this](AsyncDial::DialId, AsyncDial::Outcome outcome) {
                                        on_dialed(std::move(outcome));
                                    });
        if (!started) {
            fail(started.error());
            return;
        }
        dial_id_ = started.value();
    }

    void on_dialed(AsyncDial::Outcome outcome) {
        if (state_ != State::Dialing) {
            return;
        }
        dial_id_ = 0;
        if (!outcome.socket.valid()) {
            socket_error_ = outcome.socket_error;
            fail(outcome.error == ErrorCode::OK ? ErrorCode::SOCKET_IO_ERROR : outcome.error);
            return;
        }
        socket_error_ = 0;

        if (factory_ != nullptr) {
            // The factory only wraps the descriptor (the handshake runs later, on this loop), so
            // calling it here does no I/O.
            std::unique_ptr<Transport> built = (*factory_)(std::move(outcome.socket));
            if (built == nullptr || !is_valid_native_socket(built->fd())) {
                TINYRPC_LOG_WARN("client connection %llu: the transport factory returned no stream",
                                 static_cast<unsigned long long>(id_));
                fail(ErrorCode::CONNECTION_CLOSED);
                return;
            }
            transport_ = std::move(built);
        } else {
            transport_ = std::make_unique<PlainTransport>(std::move(outcome.socket));
        }

        state_ = State::Handshaking;
        // The dialer handed the descriptor back unregistered; from here the connection registers
        // it under its own handler.
        const Expected<void> registered =
            driver_->io().add(transport_->fd(), this, EventMask::EDGE | EventMask::READABLE);
        if (!registered) {
            fail(registered.error());
            return;
        }
        write_armed_ = false;
        read_paused_ = false;
        if (transport_->plaintext_ready()) {
            become_connected();
            return;
        }
        // The record layer produces the client's first flight itself, and an empty write is the
        // seam that asks it to: a read alone only reports what the peer sent. Without this kick a
        // backend that answers "nothing to read yet" leaves the hello unsent and both sides wait.
        const IoResult kicked = driver_->io().write(*transport_, BufferView{});
        if (kicked.failed()) {
            fail(ErrorCode::SOCKET_IO_ERROR);
            return;
        }
        pump_handshake();
    }

    // Drives the record layer's handshake from readiness. Every step goes through the same
    // Transport seam the synchronous clients use: read() advances the handshake and flushes what
    // it owes, and write(empty) retries a record the socket would not take.
    void pump_handshake() {
        std::uint8_t scratch[kHandshakeScratch];
        for (;;) {
            const IoResult received =
                driver_->io().read(*transport_, MutableBufferView(scratch, sizeof(scratch)));
            if (received.ok() && received.bytes > 0) {
                // Plaintext only appears once the handshake finished inside this very call; the
                // bytes belong to the handler, so keep them until it drains them with read().
                early_.append(scratch, static_cast<std::size_t>(received.bytes));
                break;
            }
            if (received.peer_closed()) {
                fail(ErrorCode::CONNECTION_CLOSED);
                return;
            }
            if (received.interrupted()) {
                continue;
            }
            if (received.would_block() || (received.ok() && received.bytes == 0)) {
                break;
            }
            fail(ErrorCode::SOCKET_IO_ERROR);
            return;
        }
        if (transport_->plaintext_ready()) {
            become_connected();
            return;
        }
        // The handshake may owe records the socket would not take; write interest is what retries
        // them, and write(empty) pushes what is already held. When nothing is owed the next
        // flight belongs to the peer, and read interest alone is enough.
        if (transport_->pending_output() != 0) {
            const IoResult flushed = driver_->io().write(*transport_, BufferView{});
            if (flushed.failed()) {
                fail(ErrorCode::SOCKET_IO_ERROR);
                return;
            }
        }
        set_write_interest(transport_->pending_output() != 0);
    }

    void become_connected() {
        state_ = State::Connected;
        write_armed_ = false;
        // Re-arm edge detection for the new mask: data that arrived while the handshake was still
        // finishing must be reported again under the Connected interest.
        if (!refresh_interest()) {
            return;
        }
        handler_->on_client_connected(*this);
        if (state_ == State::Connected && !read_paused_ && !early_.empty()) {
            handler_->on_client_readable(*this);
        }
    }

    // Pushes the backlog at the stream, then whatever a record layer still owes. On failure the
    // connection closes and the handler is told; on success write interest matches what remains.
    void flush_writes() {
        while (!write_.empty()) {
            const IoResult sent = driver_->io().write(*transport_, write_.view());
            if (sent.ok() && sent.bytes > 0) {
                write_.consume(static_cast<std::size_t>(sent.bytes));
                continue;
            }
            if (sent.interrupted()) {
                continue;
            }
            if ((sent.ok() && sent.bytes == 0) || sent.would_block()) {
                backlog_held_ = true;
                set_write_interest(true);
                return;
            }
            fail(ErrorCode::SOCKET_IO_ERROR);
            return;
        }
        if (transport_->pending_output() != 0) {
            const IoResult flushed = driver_->io().write(*transport_, BufferView{});
            if (flushed.failed()) {
                fail(ErrorCode::SOCKET_IO_ERROR);
                return;
            }
            if (transport_->pending_output() != 0) {
                set_write_interest(true);
                return;
            }
        }
        set_write_interest(false);
        if (backlog_held_ && write_.empty()) {
            backlog_held_ = false;
            handler_->on_client_writable(*this);
        }
    }

    EventMask interest_mask() const noexcept {
        EventMask events = EventMask::EDGE;
        // Suspended reading keeps HANGUP armed, so a peer that goes away is still noticed.
        const bool want_read =
            state_ == State::Handshaking || (state_ == State::Connected && !read_paused_);
        events = events | (want_read ? EventMask::READABLE : EventMask::HANGUP);
        if (write_armed_) {
            events = events | EventMask::WRITABLE;
        }
        return events;
    }

    bool refresh_interest() {
        if (transport_ == nullptr || state_ == State::Closed) {
            return true;
        }
        const Expected<void> updated = driver_->io().modify(transport_->fd(), interest_mask());
        if (!updated) {
            fail(updated.error());
            return false;
        }
        return true;
    }

    void set_write_interest(bool enable) {
        if (write_armed_ == enable) {
            return;
        }
        write_armed_ = enable;
        (void)refresh_interest();
    }

    ClientDriver* driver_;
    Handler* handler_;
    std::uint64_t id_ = 0;

    State state_ = State::Idle;
    std::string host_;
    std::uint16_t port_ = 0;
    std::uint64_t deadline_ms_ = 0;
    std::size_t max_write_backlog_ = CONNECTION_MAX_WRITE_BACKLOG_SIZE;
    std::shared_ptr<const tls::Snapshot> snapshot_;
    // Where a finished handshake files its session material, taken from the same handle as the
    // snapshot so a reload replaces the engine and not the peers. Null for a plaintext dial or
    // when TLS was handed over as a ready factory.
    std::shared_ptr<tls::SessionStore> session_store_;
    tls::Custom custom_;
    // The configured peer name that has to be resolved besides host_, empty when none.
    std::string target_name_;
    std::shared_ptr<const tls::Factory> factory_;

    std::size_t pending_lookups_ = 0;
    AsyncLookup::RequestId dial_request_ = 0;
    AsyncLookup::RequestId named_request_ = 0;
    EndpointSet dialed_;
    EndpointSet named_;
    ErrorCode lookup_error_ = ErrorCode::OK;
    AsyncDial::DialId dial_id_ = 0;

    std::unique_ptr<Transport> transport_;
    Buffer early_;
    Buffer write_;
    bool write_armed_ = false;
    bool read_paused_ = false;
    // The last read found the peer's FIN. Tells a close apart from a reset when the readiness
    // notification arrives without a read of its own.
    bool read_saw_eof_ = false;
    bool backlog_held_ = false;
    ErrorCode close_reason_ = ErrorCode::OK;
    int socket_error_ = 0;
};

}  // namespace tinyrpc::net::internal

#endif  // TINYRPC_NET_INTERNAL_CLIENT_CONNECTION_HPP
