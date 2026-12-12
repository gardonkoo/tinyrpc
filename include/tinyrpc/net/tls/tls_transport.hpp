#ifndef TINYRPC_NET_TLS_TLS_TRANSPORT_HPP
#define TINYRPC_NET_TLS_TLS_TRANSPORT_HPP

#include <cerrno>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <utility>

#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/net/transport.hpp"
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
    explicit TlsTransport(std::unique_ptr<Session> session) : session_(std::move(session)) {}

    ~TlsTransport() override {
        if (session_ != nullptr) {
            session_->shutdown();
        }
    }

    TlsTransport(const TlsTransport&) = delete;
    TlsTransport& operator=(const TlsTransport&) = delete;

    int fd() const noexcept override { return session_->fd(); }

    std::ptrdiff_t read(MutableBufferView destination) override {
        if (!advance_handshake()) {
            errno = EAGAIN;
            return -1;
        }
        const std::ptrdiff_t moved = session_->read(destination);
        if (moved > 0) {
            return moved;
        }
        if (moved < 0 && errno == 0) {
            // A backend reports "no plaintext yet" the way this layer does; make sure the
            // caller never reads a stale errno from some earlier syscall instead.
            errno = EAGAIN;
        }
        return moved;
    }

    std::ptrdiff_t write(BufferView source) override {
        if (!advance_handshake()) {
            // Nothing may go out before the handshake finished, and the rest of the
            // backlog stays in the connection until the record layer can take it.
            errno = EAGAIN;
            return 0;
        }
        if (!flush_owed()) {
            return -1;
        }
        if (source.empty()) {
            return 0;
        }
        const std::ptrdiff_t accepted = session_->write(source);
        if (accepted >= 0 && !flush_owed()) {
            return -1;
        }
        return accepted;
    }

    std::size_t pending_output() const noexcept override { return session_->pending_output(); }

    bool handshake_done() const noexcept { return handshake_ == HandshakeStatus::Done; }

    bool handshake_failed() const noexcept { return handshake_ == HandshakeStatus::Failed; }

    std::string peer_identity() const { return session_->peer_identity(); }

private:
    // Drives the handshake one step. False means plaintext cannot flow yet, which the caller
    // turns into EAGAIN rather than into a closed connection.
    bool advance_handshake() {
        if (handshake_ == HandshakeStatus::Done) {
            return true;
        }
        if (handshake_ == HandshakeStatus::Failed) {
            return false;
        }
        handshake_ = session_->handshake();
        (void)flush_owed();
        return handshake_ == HandshakeStatus::Done;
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
    HandshakeStatus handshake_ = HandshakeStatus::InProgress;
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
