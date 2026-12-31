#if defined(TINYRPC_IO_WINSOCK)
// Parse the bundled Winsock headers before any POSIX system header. On Cygwin
// OpenSSL's <sys/time.h> pulls in sys/select.h, whose select() prototype then
// conflicts with the w32api Winsock declaration included later by socket.hpp.
#include "tinyrpc/net/internal/winsock_headers.hpp"
#endif

#include <openssl/bio.h>
#include <openssl/core_names.h>
#include <openssl/err.h>
#include <openssl/evp.h>  // IWYU pragma: keep
#include <openssl/params.h>
#include <openssl/rand.h>    // IWYU pragma: keep
#include <openssl/ssl.h>     // IWYU pragma: keep
#include <openssl/x509v3.h>  // IWYU pragma: keep

#include <algorithm>
#include <array>
#include <cerrno>  // IWYU pragma: keep
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tls_socket_io.hpp"
#include "tls_ticket_key.hpp"

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/socket_handle.hpp"
#include "tinyrpc/net/tls/internal/provider_abi.h"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc::tls {
namespace {

// Memory BIOs, not SSL_set_fd.
//
// The socket is non-blocking, and a record that OpenSSL hands to a socket BIO which only
// takes half of it is retried inside a call the reactor is not making. Driving both BIOs
// here keeps the whole state machine in this file: every byte that leaves goes through
// drain(), so pending_output() is exact and the write interest the connection arms is the
// write interest that actually makes progress.
struct SslDeleter {
    void operator()(SSL* ssl) const noexcept {
        if (ssl != nullptr) {
            SSL_free(ssl);  // also frees the BIOs handed to it by SSL_set_bio
        }
    }
};

struct CtxDeleter {
    void operator()(SSL_CTX* context) const noexcept {
        if (context != nullptr) {
            SSL_CTX_free(context);
        }
    }
};

// What this build of OpenSSL can do. Kept here rather than exported: the ABI descriptor at
// the bottom of this file carries the same answer as plain integers, which is what the
// registry reads.
Capabilities openssl_capabilities() noexcept {
    Capabilities capabilities;
    capabilities.tls12 = true;
#if OPENSSL_VERSION_NUMBER >= 0x10101000L
    capabilities.tls13 = true;
#endif
    capabilities.client_certificate = true;
    capabilities.alpn = true;
    capabilities.sni = true;
    // Both halves exist here now: a server context leaves OpenSSL's session cache and ticket
    // issuing on (the default), and a client exports the session it gets, offers it back on the
    // next connection to the same peer, and can say whether the handshake that finished resumed
    // (SSL_session_reused). The ticket material is OpenSSL's own per-process choice, so a
    // restart makes the sessions issued before it unusable; `[tls] ticket_key` is what moves
    // that material to a file.
    capabilities.session_reuse = true;
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    // The engine's ticket callback with an EVP-MAC context is the 3.x interface; that is the
    // only one this file carries, so that is the only version that can install a deployment's
    // key.
    capabilities.session_ticket_key = true;
#endif
    return capabilities;
}

std::string last_error_text() {
    const unsigned long code = ERR_get_error();
    if (code == 0) {
        return "no error queued";
    }
    char text[256];
    ERR_error_string_n(code, text, sizeof(text));
    ERR_clear_error();
    return text;
}

class OpenSslSession final : public Session {
public:
    OpenSslSession(SSL_CTX* context, const Options* options, FdGuard socket)
        : socket_(std::move(socket)), role_(options->role) {
        ssl_.reset(SSL_new(context));
        if (ssl_ == nullptr) {
            failed_ = true;
            return;
        }
        // A record is written whole or not at all from this layer's point of view, so a
        // short plaintext write may happen inside one record and the caller's buffer may
        // move between the two calls that finish it.
        (void)SSL_set_mode(ssl_.get(), SSL_MODE_ENABLE_PARTIAL_WRITE);
        (void)SSL_set_mode(ssl_.get(), SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);

        // The BIOs are owned by the SSL from here on; they are kept as raw pointers so
        // nothing frees them twice.
        read_bio_ = BIO_new(BIO_s_mem());
        write_bio_ = BIO_new(BIO_s_mem());
        if (read_bio_ == nullptr || write_bio_ == nullptr) {
            (void)BIO_free(read_bio_);
            (void)BIO_free(write_bio_);
            read_bio_ = nullptr;
            write_bio_ = nullptr;
            failed_ = true;
            return;
        }
        SSL_set_bio(ssl_.get(), read_bio_, write_bio_);

        if (options->role == Role::Client) {
            if (!options->server_name.empty()) {
                (void)SSL_set_tlsext_host_name(ssl_.get(), options->server_name.c_str());
                // SNI and the name the certificate is compared with are separate decisions:
                // a client told to check the chain only still has to say which virtual host
                // it wants, and `SSL_set1_host` is the only one of the two that compares.
                if (options->verify_hostname &&
                    SSL_set1_host(ssl_.get(), options->server_name.c_str()) != 1) {
                    failed_ = true;
                    return;
                }
            }
            if (!options->alpn.empty()) {
                std::vector<std::uint8_t> wire = encode_alpn(options->alpn);
                if (!wire.empty() &&
                    SSL_set_alpn_protos(ssl_.get(), wire.data(),
                                        static_cast<unsigned int>(wire.size())) != 0) {
                    failed_ = true;
                    return;
                }
            }
            SSL_set_connect_state(ssl_.get());
        } else {
            SSL_set_accept_state(ssl_.get());
        }
    }

    ~OpenSslSession() override = default;

    NativeSocket fd() const noexcept override { return socket_.get(); }

    HandshakeStatus handshake() override {
        if (failed_) {
            return HandshakeStatus::Failed;
        }
        if (done_) {
            return HandshakeStatus::Done;
        }
        for (;;) {
            ERR_clear_error();
            const int result = SSL_do_handshake(ssl_.get());
            if (result == 1) {
                done_ = true;
                return drain() ? HandshakeStatus::Done : fail();
            }
            switch (SSL_get_error(ssl_.get(), result)) {
                case SSL_ERROR_WANT_READ: {
                    if (!drain()) {
                        return fail();
                    }
                    const int pumped = pump();
                    if (pumped < 0) {
                        return fail();
                    }
                    if (pumped == 0) {
                        return HandshakeStatus::InProgress;
                    }
                    break;  // new bytes: try the handshake again
                }
                case SSL_ERROR_WANT_WRITE:
                    if (!drain() || pending_output() != 0) {
                        // Either broken, or the socket is full and the record stays inside
                        // the engine; the connection arms write interest and comes back.
                        return pending_output() != 0 ? HandshakeStatus::InProgress : fail();
                    }
                    break;
                case SSL_ERROR_ZERO_RETURN:
                    // A peer that closes during the handshake has not authenticated.
                    return fail();
                default:
                    TINYRPC_LOG_WARN("tls: handshake failed: %s", last_error_text().c_str());
                    return fail();
            }
        }
    }

    std::ptrdiff_t read(MutableBufferView destination) override {
        if (!done_ || failed_) {
            errno = EAGAIN;
            return -1;
        }
        for (;;) {
            ERR_clear_error();
            const int result =
                SSL_read(ssl_.get(), destination.data(), static_cast<int>(destination.size()));
            if (result > 0) {
                if (!drain()) {
                    return -1;
                }
                return result;
            }
            switch (SSL_get_error(ssl_.get(), result)) {
                case SSL_ERROR_WANT_READ: {
                    if (!drain()) {
                        return -1;
                    }
                    const int pumped = pump();
                    if (pumped < 0) {
                        return -1;
                    }
                    if (pumped == 0) {
                        errno = EAGAIN;
                        return -1;
                    }
                    break;
                }
                case SSL_ERROR_WANT_WRITE:
                    // A key update in flight: the response record has to leave before this
                    // read can make progress, so the caller retries after the socket drains.
                    (void)drain();
                    errno = EAGAIN;
                    return -1;
                case SSL_ERROR_ZERO_RETURN:
                    return 0;
                default:
                    errno = ECONNRESET;
                    return -1;
            }
        }
    }

    std::ptrdiff_t write(BufferView source) override {
        if (!done_ || failed_) {
            errno = EAGAIN;
            return 0;
        }
        ERR_clear_error();
        const int result = SSL_write(ssl_.get(), source.data(), static_cast<int>(source.size()));
        if (result > 0) {
            if (!drain()) {
                return -1;
            }
            return result;
        }
        const int error = SSL_get_error(ssl_.get(), result);
        if (error == SSL_ERROR_WANT_WRITE || error == SSL_ERROR_WANT_READ) {
            // Nothing accepted: the record is held, and drain() below is what moves it when
            // the socket has room. Reporting 0 keeps the bytes in the caller's backlog.
            if (!drain()) {
                return -1;
            }
            errno = EAGAIN;
            return 0;
        }
        errno = ECONNRESET;
        return -1;
    }

    std::ptrdiff_t flush_pending() override {
        if (failed_) {
            errno = ECONNRESET;
            return -1;
        }
        const std::size_t before = pending_output();
        if (!drain()) {
            return -1;
        }
        const std::size_t after = pending_output();
        return static_cast<std::ptrdiff_t>(before - after);
    }

    std::size_t pending_output() const override {
        std::size_t pending = leftover_.size();
        if (write_bio_ != nullptr) {
            const std::size_t queued = static_cast<std::size_t>(BIO_ctrl_pending(write_bio_));
            pending += queued;
        }
        return pending;
    }

    std::string peer_identity() const override {
        if (ssl_ == nullptr) {
            return {};
        }
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
        X509* peer = SSL_get1_peer_certificate(ssl_.get());
#else
        X509* peer = SSL_get_peer_certificate(ssl_.get());
#endif
        if (peer == nullptr) {
            return {};
        }
        std::string name;
        char buffer[RPC_TLS_MAX_PEER_IDENTITY + 1];
        const int written = X509_NAME_get_text_by_NID(X509_get_subject_name(peer), NID_commonName,
                                                      buffer, sizeof(buffer));
        if (written > 0) {
            name.assign(buffer, static_cast<std::size_t>(written));
        }
        X509_free(peer);
        return name;
    }

    // What the handshake settled on. OpenSSL keeps the selection, so this is a read of the
    // session rather than a value this class has to remember.
    std::string negotiated_alpn() const override {
        if (ssl_ == nullptr) {
            return {};
        }
        const unsigned char* selected = nullptr;
        unsigned int length = 0;
        SSL_get0_alpn_selected(ssl_.get(), &selected, &length);
        if (selected == nullptr || length == 0) {
            return {};
        }
        const std::size_t kept =
            length < RPC_TLS_MAX_PROTOCOL_NAME ? length : RPC_TLS_MAX_PROTOCOL_NAME;
        return std::string(reinterpret_cast<const char*>(selected), kept);
    }

    void shutdown() noexcept override {
        if (ssl_ == nullptr || failed_) {
            return;
        }
        ERR_clear_error();
        (void)SSL_shutdown(ssl_.get());
        (void)drain();
    }

    // The session as the wire form OpenSSL itself serializes: one blob, no private fields
    // re-declared here.
    std::string export_session() override {
        if (ssl_ == nullptr || !done_ || failed_) {
            return {};
        }
        SSL_SESSION* session = SSL_get1_session(ssl_.get());
        if (session == nullptr) {
            return {};
        }
        const int length = i2d_SSL_SESSION(session, nullptr);
        if (length <= 0) {
            SSL_SESSION_free(session);
            return {};
        }
        std::string material(static_cast<std::size_t>(length), '\0');
        auto* cursor = reinterpret_cast<unsigned char*>(material.data());
        const int written = i2d_SSL_SESSION(session, &cursor);
        SSL_SESSION_free(session);
        if (written != length) {
            return {};
        }
        return material;
    }

    // Only a client resumes through material: what makes a later connection short is the
    // session it presents, and a server has nothing to present. A refusal here -- material
    // OpenSSL cannot parse, or a server policy that no longer holds the master key -- leaves
    // the handshake to run in full.
    bool offer_session(std::string_view material) override {
        if (ssl_ == nullptr || done_ || failed_ || material.empty()) {
            return false;
        }
        if (role_ != Role::Client) {
            return false;
        }
        const auto* source = reinterpret_cast<const unsigned char*>(material.data());
        SSL_SESSION* session =
            d2i_SSL_SESSION(nullptr, &source, static_cast<long>(material.size()));
        if (session == nullptr) {
            ERR_clear_error();
            return false;
        }
        const int accepted = SSL_set_session(ssl_.get(), session);
        SSL_SESSION_free(session);
        if (accepted != 1) {
            ERR_clear_error();
            return false;
        }
        return true;
    }

    bool resumed() const noexcept override {
        return done_ && !failed_ && ssl_ != nullptr && SSL_session_reused(ssl_.get()) == 1;
    }

private:
    static std::vector<std::uint8_t> encode_alpn(const std::vector<std::string>& names) {
        std::vector<std::uint8_t> wire;
        for (const std::string& name : names) {
            if (name.empty() || name.size() > 255) {
                return {};
            }
            wire.push_back(static_cast<std::uint8_t>(name.size()));
            wire.insert(wire.end(), name.begin(), name.end());
        }
        return wire;
    }

    HandshakeStatus fail() {
        failed_ = true;
        return HandshakeStatus::Failed;
    }

    // Moves whatever the peer already sent into the read BIO. > 0 bytes read, 0 nothing
    // available right now, -1 the socket is gone (errno says why).
    int pump() {
        std::uint8_t chunk[RPC_TLS_MAX_PLAINTEXT_RECORD];
        for (;;) {
            const std::ptrdiff_t received =
                internal::recv_socket_bytes(socket_.get(), chunk, sizeof(chunk));
            if (received > 0) {
                const int written = BIO_write(read_bio_, chunk, static_cast<int>(received));
                if (written <= 0) {
                    errno = ECONNRESET;
                    return -1;
                }
                return written;
            }
            if (received == 0) {
                // EOF before a close_notify is truncation, and during a handshake it means
                // the peer never authenticated. Both close the connection.
                errno = ECONNRESET;
                return -1;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return 0;
            }
            return -1;
        }
    }

    // Pushes every complete record towards the socket. False only for a broken socket:
    // EAGAIN keeps the remainder, and pending_output() reports it.
    bool drain() {
        std::uint8_t chunk[RPC_TLS_MAX_PLAINTEXT_RECORD];
        for (;;) {
            // Whatever a previous call could not send goes first: the record layer's byte
            // order is part of the protocol.
            if (!leftover_.empty()) {
                if (!send_leftover()) {
                    return true;  // socket full, retried on the next readiness event
                }
            }
            if (write_bio_ == nullptr || BIO_ctrl_pending(write_bio_) <= 0) {
                return true;
            }
            const int read = BIO_read(write_bio_, chunk, sizeof(chunk));
            if (read <= 0) {
                return true;
            }
            std::size_t offset = 0;
            const std::size_t total = static_cast<std::size_t>(read);
            while (offset < total) {
                const std::ptrdiff_t sent =
                    internal::send_socket_bytes(socket_.get(), chunk + offset, total - offset);
                if (sent > 0) {
                    offset += static_cast<std::size_t>(sent);
                    continue;
                }
                if (sent < 0 && errno == EINTR) {
                    continue;
                }
                if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    leftover_.assign(chunk + offset, chunk + total);
                    return true;
                }
                return false;
            }
        }
    }

    // True when the leftover is gone, false when the socket is still full.
    bool send_leftover() {
        std::size_t offset = 0;
        while (offset < leftover_.size()) {
            const std::ptrdiff_t sent = internal::send_socket_bytes(
                socket_.get(), leftover_.data() + offset, leftover_.size() - offset);
            if (sent > 0) {
                offset += static_cast<std::size_t>(sent);
                continue;
            }
            if (sent < 0 && errno == EINTR) {
                continue;
            }
            if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                leftover_.erase(leftover_.begin(),
                                leftover_.begin() + static_cast<std::ptrdiff_t>(offset));
                return false;
            }
            leftover_.clear();
            return false;
        }
        leftover_.clear();
        return true;
    }

    FdGuard socket_;
    std::unique_ptr<SSL, SslDeleter> ssl_;
    // The role this engine was built for. Only a client can be handed material to resume, and
    // asking the SSL object instead would mean trusting a state flag to answer a question the
    // configuration already answered.
    Role role_ = Role::Server;
    // Owned by ssl_ from the SSL_set_bio call onwards.
    BIO* read_bio_ = nullptr;
    BIO* write_bio_ = nullptr;
    // Ciphertext the socket refused, in send order. Kept here rather than pushed back into
    // the BIO, because a BIO is a queue and the remainder has to stay in front.
    std::vector<std::uint8_t> leftover_;
    bool done_ = false;
    bool failed_ = false;
};

int alpn_select(SSL* /*ssl*/, const unsigned char** out, unsigned char* out_length,
                const unsigned char* in, unsigned int in_length, void* argument) {
    const auto* options = static_cast<const Options*>(argument);
    for (const std::string& wanted : options->alpn) {
        unsigned int offset = 0;
        while (offset < in_length) {
            const unsigned int length = in[offset];
            if (length == 0 || offset + 1 + length > in_length) {
                break;
            }
            const auto* name = reinterpret_cast<const char*>(in + offset + 1);
            if (wanted.size() == length && std::memcmp(name, wanted.data(), length) == 0) {
                *out = in + offset + 1;
                *out_length = static_cast<unsigned char>(length);
                return SSL_TLSEXT_ERR_OK;
            }
            offset += 1 + length;
        }
    }
    return SSL_TLSEXT_ERR_NOACK;
}

// Ticket keys: the file and its layout live in tls_ticket_key.hpp because mbedTLS reads the same
// file. What stays here is how OpenSSL's callback reads the three fields out of it.
//
// The callback is asked on every ticket the context wraps or unwraps, in both TLS 1.2 and TLS
// 1.3 (libssl routes both versions through its stateless-ticket construction, which calls this
// callback with `encrypt` 1 to wrap and 0 to unwrap). Returning 1 accepts the key, 0 refuses --
// the peer then sees no resumption and runs a full handshake, which is the right answer for a
// ticket wrapped in a key this process no longer holds.
//
// The digest the ticket MAC runs on, as the parameter set EVP_MAC_init needs. OpenSSL hands the
// callback a MAC context that carries no parameters of its own, and initialising it with an
// empty set fails without queueing an error -- which is exactly the shape of a bug that only
// shows up as "tickets are issued but never resume".
struct MacDigestParams {
    char name[7] = {'S', 'H', 'A', '2', '5', '6', '\0'};
    OSSL_PARAM params[2];

    MacDigestParams() {
        params[0] = OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, name, 0);
        params[1] = OSSL_PARAM_construct_end();
    }
};

// The MAC digest is named here rather than inherited: the context libssl hands over carries no
// parameters, and EVP_MAC_init with an empty parameter set fails without saying why. Both
// protocol versions wrap tickets with HMAC-SHA256, so naming it is the same choice libssl makes
// for its own key, said out loud.
int ticket_wrap(SSL* handshake, unsigned char key_name[16], unsigned char iv[EVP_MAX_IV_LENGTH],
                EVP_CIPHER_CTX* cipher, EVP_MAC_CTX* mac, int encrypt) {
    SSL_CTX* context = SSL_get_SSL_CTX(handshake);
    auto* key = static_cast<detail::TicketKey*>(SSL_CTX_get_app_data(context));
    if (key == nullptr) {
        return 0;
    }
    if (encrypt != 0) {
        if (RAND_bytes(iv, EVP_MAX_IV_LENGTH) <= 0) {
            return 0;
        }
        std::memcpy(key_name, key->name.data(), detail::TICKET_KEY_NAME_BYTES);
        if (EVP_EncryptInit_ex(cipher, EVP_aes_256_cbc(), nullptr, key->aes_key.data(), iv) <= 0) {
            return 0;
        }
        MacDigestParams digest;
        if (EVP_MAC_init(mac, key->hmac_key.data(), detail::TICKET_KEY_HMAC_BYTES, digest.params) <=
            0) {
            return 0;
        }
        return 1;
    }

    if (std::memcmp(key_name, key->name.data(), detail::TICKET_KEY_NAME_BYTES) != 0) {
        return 0;
    }
    if (EVP_DecryptInit_ex(cipher, EVP_aes_256_cbc(), nullptr, key->aes_key.data(), iv) <= 0) {
        return 0;
    }
    MacDigestParams digest;
    if (EVP_MAC_init(mac, key->hmac_key.data(), detail::TICKET_KEY_HMAC_BYTES, digest.params) <=
        0) {
        return 0;
    }
    return 1;
}

class OpenSslContext final : public Context {
public:
    OpenSslContext(std::unique_ptr<SSL_CTX, CtxDeleter> context, Options options,
                   bool has_ticket_key, detail::TicketKey ticket_key)
        : context_(std::move(context)),
          options_(std::move(options)),
          ticket_key_(ticket_key),
          has_ticket_key_(has_ticket_key) {
        if (options_.role == Role::Server && !options_.alpn.empty()) {
            // The callback borrows options_, which lives exactly as long as this context.
            SSL_CTX_set_alpn_select_cb(context_.get(), &alpn_select, &options_);
        }
        if (has_ticket_key_) {
            // Second argument is the object the callback reads the key from; it lives in this
            // context, which is exactly as long as the `SSL_CTX` it is installed on.
            SSL_CTX_set_app_data(context_.get(), &ticket_key_);
            SSL_CTX_set_tlsext_ticket_key_evp_cb(context_.get(), &ticket_wrap);
        }
    }

    std::unique_ptr<Session> create(FdGuard socket) override {
        return std::make_unique<OpenSslSession>(context_.get(), &options_, std::move(socket));
    }

    const Capabilities& capabilities() const noexcept override { return capabilities_; }

    std::string_view provider() const noexcept override { return "openssl"; }

private:
    std::unique_ptr<SSL_CTX, CtxDeleter> context_;
    Options options_;
    detail::TicketKey ticket_key_{};
    bool has_ticket_key_ = false;
    Capabilities capabilities_ = openssl_capabilities();
};

}  // namespace

namespace {

// Builds the context the doorway below hands out. Everything above this line is ordinary
// C++ over the seam; everything below is the C ABI the registry speaks, so a binary that
// linked this archive gets TLS without the core ever seeing an OpenSSL declaration.
Expected<std::shared_ptr<Context>> build_context(const Options& options) {
    const Capabilities capabilities = openssl_capabilities();
    if (options.min_version == Version::Tls13 && !capabilities.tls13) {
        return ErrorCode::NOT_SUPPORTED;
    }
    if (options.role == Role::Server) {
        if (options.certificate_chain.empty() || options.private_key.empty()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
    }
    if (options.role == Role::Client && options.verify_peer && options.trusted_ca.empty()) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    // The configuration path refuses this by name; a caller that builds Options directly
    // reaches the same verdict here, because "verifies the chain, checks no name" is the
    // shape of a client that accepts any certificate a trusted CA ever signed.
    if (options.role == Role::Client && options.verify_peer && options.verify_hostname &&
        options.server_name.empty()) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    if (options.require_client_certificate && options.trusted_ca.empty()) {
        // Demanding a certificate without anchors cannot verify one, and accepting it
        // unverified would be the exact opposite of what the option says.
        return ErrorCode::INVALID_ARGUMENT;
    }

    std::unique_ptr<SSL_CTX, CtxDeleter> context(SSL_CTX_new(TLS_method()));
    if (context == nullptr) {
        return ErrorCode::INTERNAL_ERROR;
    }
    (void)SSL_CTX_set_min_proto_version(
        context.get(), options.min_version == Version::Tls13 ? TLS1_3_VERSION : TLS1_2_VERSION);
    // No renegotiation, no record compression, no surprises.
    (void)SSL_CTX_set_options(context.get(), SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_COMPRESSION);
    (void)SSL_CTX_set_mode(context.get(), SSL_MODE_RELEASE_BUFFERS);

    if (!options.certificate_chain.empty()) {
        if (SSL_CTX_use_certificate_chain_file(context.get(), options.certificate_chain.c_str()) !=
            1) {
            TINYRPC_LOG_WARN("tls: cannot load certificate chain %s: %s",
                             options.certificate_chain.c_str(), last_error_text().c_str());
            return ErrorCode::INVALID_ARGUMENT;
        }
    }
    if (!options.private_key.empty()) {
        if (SSL_CTX_use_PrivateKey_file(context.get(), options.private_key.c_str(),
                                        SSL_FILETYPE_PEM) != 1) {
            TINYRPC_LOG_WARN("tls: cannot load private key %s: %s", options.private_key.c_str(),
                             last_error_text().c_str());
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (SSL_CTX_check_private_key(context.get()) != 1) {
            TINYRPC_LOG_WARN("tls: private key does not match the certificate");
            return ErrorCode::INVALID_ARGUMENT;
        }
    }
    if (!options.trusted_ca.empty()) {
        if (SSL_CTX_load_verify_locations(context.get(), options.trusted_ca.c_str(), nullptr) !=
            1) {
            TINYRPC_LOG_WARN("tls: cannot load trust anchors %s: %s", options.trusted_ca.c_str(),
                             last_error_text().c_str());
            return ErrorCode::INVALID_ARGUMENT;
        }
    }

    int verify_mode = SSL_VERIFY_NONE;
    if (options.role == Role::Server) {
        if (options.require_client_certificate) {
            verify_mode = SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT;
        }
    } else if (options.verify_peer) {
        verify_mode = SSL_VERIFY_PEER;
    }
    SSL_CTX_set_verify(context.get(), verify_mode, nullptr);
    if (options.role == Role::Server) {
        // Both server halves share the bounds in constants.hpp: the session-id cache is what a
        // TLS 1.2 client resuming by id lands on, and the timeout is the lifetime hint a ticket
        // carries. Sized here rather than left to OpenSSL's defaults so a deployment sees one
        // number regardless of provider.
        (void)SSL_CTX_set_timeout(context.get(), RPC_TLS_SERVER_SESSION_LIFETIME_SECONDS);
        (void)SSL_CTX_sess_set_cache_size(context.get(), RPC_TLS_SERVER_SESSION_CACHE_MAX_ENTRIES);
    }

    // Read before the context is handed out: a path that cannot be read is a startup failure,
    // not a silent return to the per-process key that the operator was trying to escape.
    detail::TicketKey ticket_key;
    bool has_ticket_key = false;
    if (options.role == Role::Server && !options.ticket_key.empty()) {
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
        const auto loaded = detail::read_ticket_key(options.ticket_key);
        if (!loaded) {
            return loaded.error();
        }
        ticket_key = loaded.value();
        has_ticket_key = true;
#else
        // The EVP-MAC ticket callback is an OpenSSL 3 interface; on 2.x only the deprecated
        // HMAC_CTX one exists, and this file is not going to carry two implementations of the
        // same wrapper.
        TINYRPC_LOG_WARN(
            "tls: ticket_key needs OpenSSL 3; this build has %s, so tickets keep the "
            "per-process key",
            OPENSSL_VERSION_TEXT);
        return ErrorCode::NOT_SUPPORTED;
#endif
    }

    return std::shared_ptr<Context>(
        std::make_shared<OpenSslContext>(std::move(context), options, has_ticket_key, ticket_key));
}

// ---- the C ABI ----------------------------------------------------------------

void set_error(char* error, size_t error_len, const std::string& text) {
    if (error == nullptr || error_len == 0) {
        return;
    }
    const size_t copied = text.size() < error_len - 1 ? text.size() : error_len - 1;
    std::memcpy(error, text.data(), copied);
    error[copied] = '\0';
}

Options options_from(const tinyrpc_tls_config_v1& config) {
    Options options;
    options.role = config.role == TINYRPC_TLS_ROLE_CLIENT ? Role::Client : Role::Server;
    options.certificate_chain = config.certificate_chain != nullptr ? config.certificate_chain : "";
    options.private_key = config.private_key != nullptr ? config.private_key : "";
    options.trusted_ca = config.trusted_ca != nullptr ? config.trusted_ca : "";
    options.require_client_certificate = config.require_client_certificate != 0;
    options.verify_peer = config.verify_peer != 0;
    options.min_version =
        config.min_version == TINYRPC_TLS_VERSION_13 ? Version::Tls13 : Version::Tls12;
    options.server_name = config.server_name != nullptr ? config.server_name : "";
    // Absent means "compare": that is what every provider did before the field existed.
    options.verify_hostname = config.verify_hostname != 0;
    options.ticket_key = config.ticket_key != nullptr ? config.ticket_key : "";
    if (config.alpn != nullptr) {
        for (const char* const* name = config.alpn; *name != nullptr; ++name) {
            options.alpn.emplace_back(*name);
        }
    }
    return options;
}

// The handle is a boxed shared_ptr: a session keeps the context alive through it, the same
// way the C++ seam does, and the ABI never exposes the difference.
using ContextHandle = std::shared_ptr<Context>;

void* abi_context_new(const tinyrpc_tls_config_v1* config, char* error, size_t error_len) {
    if (config == nullptr) {
        set_error(error, error_len, "no TLS configuration was provided");
        return nullptr;
    }
    auto built = build_context(options_from(*config));
    if (!built) {
        set_error(
            error, error_len,
            "openssl refused the configuration: " + std::string(tinyrpc::to_string(built.error())));
        return nullptr;
    }
    return new ContextHandle(std::move(built.value()));
}

void abi_context_free(void* context) {
    delete static_cast<ContextHandle*>(context);
}

void* abi_session_new(void* context, uintptr_t socket_handle, char* error, size_t error_len) {
    if (context == nullptr) {
        set_error(error, error_len, "no TLS context");
        return nullptr;
    }
    auto session = static_cast<ContextHandle*>(context)->get()->create(
        FdGuard(static_cast<NativeSocket>(socket_handle)));
    if (session == nullptr) {
        set_error(error, error_len, "openssl could not create a session");
        return nullptr;
    }
    return session.release();
}

void abi_session_free(void* session) {
    delete static_cast<Session*>(session);
}

int abi_handshake(void* session) {
    switch (static_cast<Session*>(session)->handshake()) {
        case HandshakeStatus::Done:
            return TINYRPC_TLS_HANDSHAKE_DONE;
        case HandshakeStatus::Failed:
            return TINYRPC_TLS_HANDSHAKE_FAILED;
        case HandshakeStatus::InProgress:
            break;
    }
    return TINYRPC_TLS_HANDSHAKE_IN_PROGRESS;
}

long abi_read(void* session, unsigned char* destination, size_t length) {
    return static_cast<long>(
        static_cast<Session*>(session)->read(MutableBufferView(destination, length)));
}

long abi_write(void* session, const unsigned char* source, size_t length) {
    return static_cast<long>(static_cast<Session*>(session)->write(BufferView(source, length)));
}

long abi_flush_pending(void* session) {
    return static_cast<long>(static_cast<Session*>(session)->flush_pending());
}

size_t abi_pending_output(void* session) {
    return static_cast<Session*>(session)->pending_output();
}

size_t abi_peer_identity(void* session, char* out, size_t length) {
    const std::string identity = static_cast<Session*>(session)->peer_identity();
    if (out == nullptr || length == 0) {
        return 0;
    }
    const size_t copied = identity.size() < length - 1 ? identity.size() : length - 1;
    std::memcpy(out, identity.data(), copied);
    out[copied] = '\0';
    return copied;
}

void abi_shutdown(void* session) {
    static_cast<Session*>(session)->shutdown();
}

size_t abi_negotiated_alpn(void* session, char* out, size_t length) {
    const std::string protocol = static_cast<Session*>(session)->negotiated_alpn();
    if (out == nullptr || length == 0) {
        return 0;
    }
    const size_t copied = protocol.size() < length - 1 ? protocol.size() : length - 1;
    std::memcpy(out, protocol.data(), copied);
    out[copied] = '\0';
    return copied;
}

size_t abi_session_export(void* session, unsigned char* out, size_t length) {
    const std::string material = static_cast<Session*>(session)->export_session();
    if (material.empty()) {
        return 0;
    }
    if (out != nullptr && length >= material.size()) {
        std::copy_n(material.begin(), static_cast<std::ptrdiff_t>(material.size()), out);
    }
    return material.size();
}

int abi_session_import(void* session, const unsigned char* source, size_t length) {
    if (source == nullptr || length == 0) {
        return 0;
    }
    const std::string_view material(reinterpret_cast<const char*>(source), length);
    return static_cast<Session*>(session)->offer_session(material) ? 1 : 0;
}

int abi_session_reused(void* session) {
    return static_cast<Session*>(session)->resumed() ? 1 : 0;
}

}  // namespace
}  // namespace tinyrpc::tls

extern "C" const tinyrpc_tls_provider_v1* tinyrpc_tls_provider_openssl_v1(void) {
    static const tinyrpc_tls_provider_v1 provider = {
        TINYRPC_TLS_ABI_VERSION,
        "openssl",
        {1U, static_cast<unsigned int>(OPENSSL_VERSION_NUMBER >= 0x10101000L ? 1 : 0), 1U, 1U, 1U,
         1U, static_cast<unsigned int>(OPENSSL_VERSION_NUMBER >= 0x30000000L ? 1 : 0)},
        &tinyrpc::tls::abi_context_new,
        &tinyrpc::tls::abi_context_free,
        &tinyrpc::tls::abi_session_new,
        &tinyrpc::tls::abi_session_free,
        &tinyrpc::tls::abi_handshake,
        &tinyrpc::tls::abi_read,
        &tinyrpc::tls::abi_write,
        &tinyrpc::tls::abi_flush_pending,
        &tinyrpc::tls::abi_pending_output,
        &tinyrpc::tls::abi_peer_identity,
        &tinyrpc::tls::abi_shutdown,
        &tinyrpc::tls::abi_negotiated_alpn,
        &tinyrpc::tls::abi_session_export,
        &tinyrpc::tls::abi_session_import,
        &tinyrpc::tls::abi_session_reused,
    };
    return &provider;
}
