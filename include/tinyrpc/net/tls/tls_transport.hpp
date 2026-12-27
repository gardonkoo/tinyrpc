#ifndef TINYRPC_NET_TLS_TLS_TRANSPORT_HPP
#define TINYRPC_NET_TLS_TLS_TRANSPORT_HPP

#include <cerrno>  // IWYU pragma: keep
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "tinyrpc/net/io_status.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc::tls {

// The Transport a Connection talks to when the peer is authenticated.
//
// Everything above it is unchanged: framing, the read buffer, the write backlog and the
// reactor all assume "a read may return less than asked, a write may take only part of a
// frame", which is exactly what a record layer does. The two places where it is not the
// same are handled here:
//
//   * The handshake runs first, driven by the same read and write events. Until it is Done
//     read() moves no plaintext and reports "nothing right now", and the bytes the
//     handshake itself produces go out through flush_owed().
//   * A record is produced whole. If the socket takes half of it the rest is owed,
//     pending_output() reports it so the reactor keeps write interest, and write(empty) is
//     the call that retries it.
class TlsTransport final : public Transport {
public:
    explicit TlsTransport(std::unique_ptr<Session> session,
                          std::function<void(Session&)> on_handshake_done = {},
                          std::function<void(Session&)> on_close = {})
        : session_(std::move(session)),
          on_handshake_done_(std::move(on_handshake_done)),
          on_close_(std::move(on_close)) {}

    ~TlsTransport() override {
        if (session_ != nullptr) {
            // The last chance to take material off the engine, before the close_notify and the
            // teardown make it unreadable. TLS 1.3 hands the ticket over *after* the handshake
            // finished, so a client that only looked at that moment would store a session it
            // cannot resume from -- the second hook is what makes the first one useful there.
            if (on_close_ && handshake_ == HandshakeStatus::Done) {
                on_close_(*session_);
            }
            session_->shutdown();
        }
    }

    TlsTransport(const TlsTransport&) = delete;
    TlsTransport& operator=(const TlsTransport&) = delete;

    NativeSocket fd() const noexcept override { return session_->fd(); }

    std::ptrdiff_t read(MutableBufferView destination) override {
        if (!advance_handshake()) {
            return cannot_flow(-1);
        }
        const std::ptrdiff_t moved = session_->read(destination);
        if (moved < 0) {
            if (errno == 0) {
                // A backend reports "no plaintext yet" the way this layer does; make sure the
                // caller never reads a stale errno from some earlier syscall instead.
                errno = EAGAIN;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                last_status_ = IoStatus::WOULD_BLOCK;
            } else if (socket_error_reset(errno)) {
                // A reset or a broken pipe is the peer's close, the same verdict a plain read
                // gives it. Reporting FAILED here would turn a closed peer into IO_ERROR for
                // every caller that used to see PEER_CLOSED.
                last_status_ = IoStatus::PEER_CLOSED;
            } else {
                last_status_ = IoStatus::FAILED;
            }
            return moved;
        }
        // Zero is the peer's close in this vocabulary, not "nothing yet": the record layer
        // reports it only once the stream is finished.
        return settle(moved, IoStatus::PEER_CLOSED);
    }

    std::ptrdiff_t write(BufferView source) override {
        if (!advance_handshake()) {
            // Nothing may go out before the handshake finished, and the rest of the
            // backlog stays in the connection until the record layer can take it.
            return cannot_flow(0);
        }
        if (!flush_owed()) {
            return settle(-1, IoStatus::WOULD_BLOCK);
        }
        if (source.empty()) {
            // The retry of an owed record: nothing was accepted, which is the answer until the
            // socket drains.
            return settle(0, IoStatus::WOULD_BLOCK);
        }
        const std::ptrdiff_t accepted = session_->write(source);
        if (accepted >= 0 && !flush_owed()) {
            return settle(-1, IoStatus::WOULD_BLOCK);
        }
        return settle(accepted, IoStatus::WOULD_BLOCK);
    }

    // Both engines produce one record per call and neither accepts a scatter list, so the
    // parts of one frame are merged into a single record when they are small enough. Below
    // kScatterMergeLimit the copy is cheaper than the record it saves — its header, its tag,
    // a cipher call and a send — while above it a second record is the better trade, because
    // copying the body is exactly what this path exists to avoid.
    std::ptrdiff_t write_scatter(const BufferView* parts, std::size_t count) override {
        if (!advance_handshake()) {
            return cannot_flow(0);
        }
        if (!flush_owed()) {
            return settle(-1, IoStatus::WOULD_BLOCK);
        }
        std::size_t total = 0;
        for (std::size_t index = 0; index < count; ++index) {
            total += parts[index].size();
        }
        // The bytes go out in the caller's order either way, so the answer to "how many were
        // accepted" maps straight back onto the parts.
        if (total != 0 && total <= kScatterMergeLimit) {
            scratch_.clear();
            for (std::size_t index = 0; index < count; ++index) {
                scratch_.append(parts[index]);
            }
            const std::ptrdiff_t accepted = session_->write(scratch_.view());
            if (accepted >= 0 && !flush_owed()) {
                return settle(-1, IoStatus::WOULD_BLOCK);
            }
            return settle(accepted, IoStatus::WOULD_BLOCK);
        }
        std::ptrdiff_t written = 0;
        for (std::size_t index = 0; index < count; ++index) {
            const BufferView part = parts[index];
            if (part.empty()) {
                continue;
            }
            const std::ptrdiff_t accepted = session_->write(part);
            if (accepted < 0) {
                return settle(written == 0 ? accepted : written, IoStatus::WOULD_BLOCK);
            }
            written += accepted;
            if (static_cast<std::size_t>(accepted) < part.size()) {
                break;
            }
        }
        if (!flush_owed()) {
            return settle(written == 0 ? -1 : written, IoStatus::WOULD_BLOCK);
        }
        return settle(written, IoStatus::WOULD_BLOCK);
    }

    std::size_t pending_output() const noexcept override { return session_->pending_output(); }

    bool uses_driver_socket_io() const noexcept override { return true; }

    // Read from the session once, when the handshake completes, and remembered: the answer
    // cannot change after the handshake, and a listener that demultiplexes asks on every
    // connection it accepts rather than on every frame.
    std::string_view negotiated_protocol() const noexcept override { return protocol_; }

    // The verdict behind the last call, in the vocabulary the state machines speak. The errno
    // contract above stays for POSIX callers; this is the answer a caller on a completion
    // backend has no other way to get.
    std::optional<IoStatus> last_status() const noexcept override { return last_status_; }

    // A frame whose prefix and body fit this many bytes together leaves as one record.
    static constexpr std::size_t kScatterMergeLimit = 1024;

    bool handshake_done() const noexcept { return handshake_ == HandshakeStatus::Done; }

    // The handshake is the only thing that stands between an accepted socket and plaintext, and
    // until it finishes nothing about the connection's protocol is decided.
    bool plaintext_ready() const noexcept override {
        return handshake_ == HandshakeStatus::Done && !broken_;
    }

    bool handshake_failed() const noexcept { return handshake_ == HandshakeStatus::Failed; }

    std::string peer_identity() const { return session_->peer_identity(); }

private:
    // Drives the handshake one step. False means plaintext cannot flow, either because the
    // handshake is still in progress or because it went wrong; cannot_flow() turns the two
    // apart for the caller.
    bool advance_handshake() {
        if (broken_) {
            return false;
        }
        if (handshake_ == HandshakeStatus::Done) {
            return true;
        }
        if (handshake_ == HandshakeStatus::Failed) {
            return false;
        }
        handshake_ = session_->handshake();
        if (handshake_ == HandshakeStatus::Done) {
            protocol_ = session_->negotiated_alpn();
            // Once, at the moment the answer exists: whether this handshake resumed, and what
            // material it produced, are both decisions no later call can improve on -- the
            // material itself can, which is what the close-time hook is for.
            if (on_handshake_done_) {
                on_handshake_done_(*session_);
            }
        }
        if (!flush_owed()) {
            // The socket died while the handshake was producing bytes. Keep the verdict so
            // every later call answers it, instead of telling the caller to try again and
            // handing the next frame to a peer that is gone.
            broken_ = true;
            broken_errno_ = errno != 0 ? errno : EPIPE;
            return false;
        }
        return handshake_ == HandshakeStatus::Done;
    }

    // The answer while plaintext cannot flow: a socket that died, or a handshake that ended in
    // failure, is an error that reaches the connection; a handshake still in progress is "try
    // later". `waiting` is that second answer.
    //
    // A failed handshake belongs on the fatal side: the engine will not try again, so reporting
    // "try later" would leave the peer waiting for an event that never comes -- a listener until
    // its handshake timeout, a client until its connect deadline. Transport's contract calls a
    // negative answer what it is: the stream is broken.
    std::ptrdiff_t cannot_flow(std::ptrdiff_t waiting) {
        if (broken_ || handshake_ == HandshakeStatus::Failed) {
            errno = broken_ && broken_errno_ != 0 ? broken_errno_ : EPIPE;
            last_status_ = IoStatus::FAILED;
            return -1;
        }
        errno = EAGAIN;
        last_status_ = IoStatus::WOULD_BLOCK;
        return waiting;
    }

    // Records the verdict callers read through last_status(). `when_none` is what zero means
    // for this direction: a read's zero is the peer's close, a write's is back pressure.
    std::ptrdiff_t settle(std::ptrdiff_t moved, IoStatus when_none) {
        if (moved > 0) {
            last_status_ = IoStatus::OK;
        } else if (moved == 0) {
            last_status_ = when_none;
        } else {
            last_status_ = IoStatus::FAILED;
        }
        return moved;
    }

    // Pushes what the engine owes. False only for a broken socket: EAGAIN is "try later",
    // and the remainder stays visible through pending_output().
    bool flush_owed() {
        while (session_->pending_output() != 0) {
            const std::ptrdiff_t sent = session_->flush_pending();
            if (sent > 0) {
                continue;
            }
            if (sent == 0) {
                return true;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return true;
            }
            return false;
        }
        return true;
    }

    std::unique_ptr<Session> session_;
    // Optional hooks the client path installs to keep its session material. A server passes
    // neither: it issues the ticket, it does not carry one.
    std::function<void(Session&)> on_handshake_done_;
    std::function<void(Session&)> on_close_;
    // Reused across calls so a merged record does not allocate per frame.
    Buffer scratch_;
    // What ALPN settled on, captured once when the handshake finished.
    std::string protocol_;
    // The answer last_status() reports. Set by every exit of read(), write() and write_scatter().
    std::optional<IoStatus> last_status_;
    HandshakeStatus handshake_ = HandshakeStatus::InProgress;
    // Set when a send failed for good, so the failure outlives the call that found it.
    bool broken_ = false;
    int broken_errno_ = 0;
};

// Builds the factory ConnectionManager::Options::transport_factory expects. The context is
// shared so the manager's per-accept callback does not have to own the configuration.
inline std::function<std::unique_ptr<Transport>(FdGuard)> make_transport_factory(
    std::shared_ptr<Context> context) {
    return [context = std::move(context)](FdGuard socket) -> std::unique_ptr<Transport> {
        return std::make_unique<TlsTransport>(context->create(std::move(socket)));
    };
}

}  // namespace tinyrpc::tls

#endif  // TINYRPC_NET_TLS_TLS_TRANSPORT_HPP
