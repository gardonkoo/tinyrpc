#ifndef TINYRPC_NET_TLS_TLS_HPP
#define TINYRPC_NET_TLS_TLS_HPP

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "tinyrpc/net/socket_handle.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc::tls {

// An authenticated byte stream, as a seam rather than as a dependency.
//
// The core library is header only and links nothing, so the record layer lives behind
// these two interfaces: `Context` is what one configuration produces and keeps for the
// life of a process, `Session` is one connection's engine. A backend decides *how* a
// handshake runs; this layer decides *when* it is driven, and it never assumes that one
// read returns one record or that a write is a whole frame.
//
// Three rules hold for every implementation, because the reactor depends on them:
//   * Nothing blocks. A handshake that needs more bytes says so and returns; the reactor
//     calls again when the socket has something.
//   * A read that has no plaintext to hand over reports "nothing right now" the way the
//     plain transport does: -1 with errno EAGAIN. Zero means the peer closed the stream,
//     which is what closes the connection.
//   * Bytes the engine still owes the socket are visible through pending_output(), and
//     write(empty) is how the connection asks the engine to flush them.

enum class Role : std::uint8_t { Client, Server };

// The protocol floor a configuration asks for. There is no "any": a deployment states what
// it accepts, and a backend that cannot reach it fails at startup instead of quietly
// negotiating something weaker.
enum class Version : std::uint8_t { Tls12, Tls13 };

enum class HandshakeStatus : std::uint8_t {
    InProgress,
    Done,
    Failed,
};

// What a backend can actually do. A configuration is checked against this before the first
// connection, because "the operator asked for TLS 1.3 and this build of mbedTLS predates
// it" is a startup error, not a runtime surprise on the first peer.
struct Capabilities {
    bool tls12 = true;
    bool tls13 = false;
    bool client_certificate = false;  // can be demanded from the peer
    bool alpn = false;
    bool sni = false;
    // This context can take part in resumption in the role it was built for: it exports
    // material a later connection can carry, accepts material from an earlier one, and can
    // say whether the handshake that finished resumed. All three have to hold, so the flag
    // describes what a caller can do with this context rather than what the library under it
    // is capable of -- the difference is the whole reason the field exists.
    bool session_reuse = false;
    // This context can wrap and unwrap tickets in a key the deployment supplies, so its tickets
    // outlive the process instead of dying with the per-process key. Server side only: a client
    // stores what the server wrapped and holds no key of its own.
    bool session_ticket_key = false;
};

// One process wide TLS configuration. Paths are PEM files; the empty string means "not
// configured", and which combinations are legal depends on the role (a server needs a
// certificate and a key, a client needs a CA unless it is told not to verify).
struct Options {
    Role role = Role::Server;
    std::string certificate_chain;
    std::string private_key;
    // Client side: the trust anchors. Empty with `verify_peer` on is an error rather than a
    // silent fallback to the system store: what a process trusts is a deployment decision.
    std::string trusted_ca;
    bool require_client_certificate = false;
    bool verify_peer = true;
    // Client side only: compare the certificate with `server_name`. On by default, because a
    // chain check without a name accepts any certificate a trusted CA ever signed -- the
    // exact mismatch verification exists to catch. Turning it off is the documented way to
    // reach an IP literal or a certificate whose SAN cannot express the address, and it is
    // a sentence in the configuration rather than an omission nobody noticed.
    bool verify_hostname = true;
    Version min_version = Version::Tls12;
    // Preference order, most wanted first. Empty means no ALPN is offered.
    std::vector<std::string> alpn;
    // Client side only: the name sent in SNI and checked against the certificate.
    std::string server_name;
    // Server side only: a file holding one 80-byte ticket key written as one line of 160 hex
    // characters -- 16-byte name, 32-byte AES key, 32-byte HMAC key. Empty leaves the engine's
    // per-process random key, which is also what a restart throws away.
    std::string ticket_key;
};

// One connection's record layer. The session owns the descriptor it was built from, the
// same way the plain transport does, so the reactor watches what the engine reads.
class Session {
public:
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    virtual ~Session() = default;

    // The descriptor the reactor watches. Always the socket underneath, never a pipe.
    virtual NativeSocket fd() const noexcept = 0;

    // Advances the handshake as far as the socket allows. Idempotent once Done or Failed.
    // A backend that needs to write during the handshake leaves those bytes in
    // pending_output(); the caller flushes them and calls again.
    virtual HandshakeStatus handshake() = 0;

    // Plaintext in, plaintext out, with the same contract as Transport::read/write:
    // > 0 bytes moved. A read with nothing available reports -1 with errno EAGAIN, a write
    // the engine buffered in full reports 0.
    virtual std::ptrdiff_t read(MutableBufferView destination) = 0;
    virtual std::ptrdiff_t write(BufferView source) = 0;

    // Pushes the ciphertext the engine already holds towards the socket. > 0 bytes sent,
    // 0 when nothing is owed or the socket is full, -1 with errno on a broken socket. This
    // is separate from write() because the handshake owes bytes before any plaintext
    // exists, and because a record that the socket took only half of has to be retried by
    // the readiness event rather than by a new frame.
    virtual std::ptrdiff_t flush_pending() = 0;

    // Ciphertext the engine still owes the socket.
    virtual std::size_t pending_output() const = 0;

    // The peer's authenticated name (subject CN, or the SAN that matched), truncated to
    // RPC_TLS_MAX_PEER_IDENTITY. Empty when the peer presented no certificate.
    virtual std::string peer_identity() const = 0;

    // The application protocol ALPN settled on, empty when the handshake has not finished,
    // when the peer sent no ALPN extension, or when the two ends agreed on nothing. A caller
    // that serves one protocol can ignore it; a port that answers HTTP/1 and HTTP/2 on the
    // same socket cannot, because before the first byte arrives this is the only thing that
    // says which one the peer expects.
    virtual std::string negotiated_alpn() const { return {}; }

    // Session material: the bytes one finished handshake produced that let a later connection
    // to the same peer skip the asymmetric part of the next one. Empty when this engine kept
    // nothing to reuse, which is also the answer for a context whose capabilities do not claim
    // session_reuse.
    //
    // Material is not a verdict. Handing it to a peer other than the one it came from breaks
    // the identity rules, and no engine can notice on the caller's behalf: that is why the
    // store in this tree keys it by (host, port, SNI, ALPN) and by nothing else, and why the
    // material carries no name, no address and no "this peer is trusted" of its own.
    virtual std::string export_session() { return {}; }

    // Offers material from an earlier handshake to this one, before the first handshake()
    // call. False means the engine refused it -- wrong role, material from another version, a
    // server that no longer holds the ticket key, or an engine that cannot resume at all --
    // and the handshake then runs in full instead of failing, because "the shortcut is gone"
    // is not a reason to refuse a peer.
    virtual bool offer_session(std::string_view /*material*/) { return false; }

    // Whether the handshake that finished was a resumption. False while it has not finished,
    // and false for an engine that cannot tell a resumed handshake from a full one.
    virtual bool resumed() const noexcept { return false; }

    // Best effort close_notify. Never throws and never blocks; a failure here is not worth
    // a log line, because the connection is being torn down anyway.
    virtual void shutdown() noexcept = 0;

protected:
    Session() = default;
};

// A configuration resolved once and reused for every connection it accepts or starts.
class Context {
public:
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;
    virtual ~Context() = default;

    // Takes ownership of the descriptor and builds the engine for it. The context must
    // outlive every session it produced.
    virtual std::unique_ptr<Session> create(FdGuard socket) = 0;

    virtual const Capabilities& capabilities() const noexcept = 0;

    // The provider name this context came from, for the startup log.
    virtual std::string_view provider() const noexcept = 0;

protected:
    Context() = default;
};

}  // namespace tinyrpc::tls

#endif  // TINYRPC_NET_TLS_TLS_HPP
