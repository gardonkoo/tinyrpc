#if defined(TINYRPC_IO_WINSOCK)
// Parse the bundled Winsock headers before any POSIX system header. On Cygwin
// OpenSSL's <sys/time.h> pulls in sys/select.h, whose select() prototype then
// conflicts with the w32api Winsock declaration included later by socket.hpp.
#include "tinyrpc/net/internal/winsock_headers.hpp"
#endif

// The mbedTLS backend: the same seam as the OpenSSL one, over a different library.
//
// Nothing below `build_context` is mbedTLS specific — the ABI glue is a copy of the OpenSSL
// file's, because the point of the ABI is that two backends are indistinguishable from the
// outside. Only this file includes a `mbedtls/` header, and only this file has to be
// revisited when the library's API changes.
//
// The engine is driven over private buffers rather than by handing mbedTLS the socket.
// `mbedtls_ssl_set_bio` would let the library write to the descriptor itself, and then a
// record that the socket took only half of would live inside mbedTLS with no way to ask how
// much is still owed: `mbedtls_ssl_flush_output` is not public, and pending_output() would
// have to be answered by reading `ssl.out_left`, which is an implementation detail. Owning
// both buffers keeps the accounting exact and keeps the reactor's rule intact — every byte
// that leaves goes through drain(), so the write interest the connection arms is the write
// interest that actually makes progress.

#include "mbedtls/build_info.h"  // IWYU pragma: keep

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/pk.h"
#include "mbedtls/ssl.h"
#if defined(MBEDTLS_SSL_SESSION_TICKETS) && defined(MBEDTLS_SSL_TICKET_C)
#include "mbedtls/ssl_ticket.h"
#endif
#if defined(MBEDTLS_SSL_CACHE_C)
#include "mbedtls/ssl_cache.h"
#endif
#include "mbedtls/x509_crt.h"

#include <algorithm>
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

// mbedTLS 3.5 exposes no call that answers "did the handshake that finished resume?". What it
// does expose is what makes a resumption happen: on the server, the ticket parse callback and
// the session-id cache get callback both returning 0 during the handshake that then takes the
// abbreviated path. A thread-local flag raised by those two callbacks and read back right after
// the engine call that ran them answers the same question without touching a private structure:
// mbedtls_ssl_handshake runs the callback and returns on the same thread, so the flag cannot be
// seen by another session's handshake step.
thread_local bool g_resumption_observed = false;

// Where the legacy session identifier sits in mbedTLS's serialized TLS 1.2 session:
// 5-byte version/config header, 1-byte protocol version, the 8-byte start time when the library
// carries one, 2-byte ciphersuite, then the length byte followed by a fixed 32-byte buffer.
// Used only to leave that field out when comparing two exports of the same connection; the
// compare stays inside one mbedTLS version because the serialized form carries its version.
#if defined(MBEDTLS_HAVE_TIME)
inline constexpr std::size_t SESSION_LEGACY_ID_LENGTH_OFFSET = 16;
#else
inline constexpr std::size_t SESSION_LEGACY_ID_LENGTH_OFFSET = 8;
#endif
inline constexpr std::size_t SESSION_LEGACY_ID_END = SESSION_LEGACY_ID_LENGTH_OFFSET + 1 + 32;

#if defined(MBEDTLS_SSL_SESSION_TICKETS) && defined(MBEDTLS_SSL_TICKET_C)
int ticket_write_cb(void* context, const mbedtls_ssl_session* session, unsigned char* start,
                    const unsigned char* end, size_t* length, std::uint32_t* lifetime) {
    return mbedtls_ssl_ticket_write(static_cast<mbedtls_ssl_ticket_context*>(context), session,
                                    start, end, length, lifetime);
}

int ticket_parse_cb(void* context, mbedtls_ssl_session* session, unsigned char* buffer,
                    size_t length) {
    const int result = mbedtls_ssl_ticket_parse(static_cast<mbedtls_ssl_ticket_context*>(context),
                                                session, buffer, length);
    if (result == 0) {
        g_resumption_observed = true;
    }
    return result;
}
#endif

#if defined(MBEDTLS_SSL_CACHE_C)
int cache_get_cb(void* context, const unsigned char* session_id, size_t session_id_length,
                 mbedtls_ssl_session* session) {
    const int result = mbedtls_ssl_cache_get(context, session_id, session_id_length, session);
    if (result == 0) {
        g_resumption_observed = true;
    }
    return result;
}
#endif

// What this build of mbedTLS can do. TLS 1.3 is a compile time property of the library:
// mbedTLS 2.x cannot negotiate it at all, and a build of 3.x can have it switched off, so
// the answer is read from the configuration rather than assumed from the version number.
Capabilities mbedtls_capabilities() noexcept {
    Capabilities capabilities;
    capabilities.tls12 = true;
#if defined(MBEDTLS_SSL_PROTO_TLS1_3)
    capabilities.tls13 = true;
#endif
    capabilities.client_certificate = true;
    capabilities.alpn = true;
    capabilities.sni = true;
    // Both halves of resumption exist here: the server wraps tickets in a context that can also
    // be handed its own key, and keeps a bounded session-id cache; the client exports the
    // session the handshake produced, offers it on the next connection and can say whether that
    // connection resumed. TLS 1.3 is off in the bundled configuration, so what resumes is
    // TLS 1.2 -- tickets and session ids, whichever the peer offered.
#if defined(MBEDTLS_SSL_SESSION_TICKETS) && defined(MBEDTLS_SSL_TICKET_C) && \
    defined(MBEDTLS_SSL_CACHE_C)
    capabilities.session_reuse = true;
    // `[tls] ticket_key` reaches mbedtls_ssl_ticket_rotate: the AES key and the first four bytes
    // of the key name out of the same 80-byte file OpenSSL reads.
    capabilities.session_ticket_key = true;
#endif
    return capabilities;
}

std::string mbedtls_error_text(int code) {
#if defined(MBEDTLS_ERROR_C)
    char buffer[256];
    buffer[0] = '\0';
    (void)mbedtls_strerror(code, buffer, sizeof(buffer));
    return buffer;
#else
    // Built without the error strings: the number is still worth the log line.
    return "mbedtls error " + std::to_string(code);
#endif
}

// The CN out of a formatted DN ("CN=localhost, O=acme"), which is what the OpenSSL backend
// reports and therefore what a caller comparing the two will expect.
std::string common_name_of(const mbedtls_x509_crt& certificate) {
    char dn[RPC_TLS_MAX_PEER_IDENTITY * 4];
    dn[0] = '\0';
    const int written = mbedtls_x509_dn_gets(dn, sizeof(dn), &certificate.subject);
    if (written <= 0) {
        return {};
    }
    const std::string_view text(dn, static_cast<std::size_t>(written));
    const std::size_t start = text.find("CN=");
    if (start == std::string_view::npos) {
        return {};
    }
    std::size_t end = text.find(',', start);
    if (end == std::string_view::npos) {
        end = text.size();
    }
    std::string name(text.substr(start + 3, end - start - 3));
    while (!name.empty() && name.back() == ' ') {
        name.pop_back();
    }
    if (name.size() > RPC_TLS_MAX_PEER_IDENTITY) {
        name.resize(RPC_TLS_MAX_PEER_IDENTITY);
    }
    return name;
}

class MbedTlsContext;

class MbedTlsSession final : public Session {
public:
    MbedTlsSession(mbedtls_ssl_config* config, const Options* options, FdGuard socket)
        : socket_(std::move(socket)), options_(options) {
        mbedtls_ssl_init(&ssl_);
        if (mbedtls_ssl_setup(&ssl_, config) != 0) {
            failed_ = true;
            return;
        }
        mbedtls_ssl_set_bio(&ssl_, this, &MbedTlsSession::buffer_send, &MbedTlsSession::buffer_recv,
                            nullptr);
        if (options_->role == Role::Client && !options_->server_name.empty()) {
            // Both SNI and, by default, the name the certificate is checked against come from
            // this one call. When only SNI is wanted the context installs a verification of its
            // own, which is the one way to keep the virtual host and drop the comparison.
            if (mbedtls_ssl_set_hostname(&ssl_, options_->server_name.c_str()) != 0) {
                failed_ = true;
            }
        }
    }

    ~MbedTlsSession() override { mbedtls_ssl_free(&ssl_); }

    MbedTlsSession(const MbedTlsSession&) = delete;
    MbedTlsSession& operator=(const MbedTlsSession&) = delete;

    NativeSocket fd() const noexcept override { return socket_.get(); }

    // A session whose setup failed is reported as Failed rather than built and handed out.
    bool ok() const noexcept { return !failed_; }

    HandshakeStatus handshake() override {
        if (failed_) {
            return HandshakeStatus::Failed;
        }
        if (done_) {
            return HandshakeStatus::Done;
        }
        for (;;) {
            g_resumption_observed = false;
            const int result = mbedtls_ssl_handshake(&ssl_);
            if (g_resumption_observed) {
                // A ticket was parsed or a cached session id was found during this very step:
                // the engine is taking the abbreviated path. Kept because the flag is cleared
                // again on the next step.
                resumed_ = true;
                g_resumption_observed = false;
            }
            if (result == 0) {
                done_ = true;
                return drain() ? HandshakeStatus::Done : fail();
            }
            if (result == MBEDTLS_ERR_SSL_WANT_READ || result == MBEDTLS_ERR_SSL_WANT_WRITE) {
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
                continue;  // new bytes: let the handshake consume them
            }
            TINYRPC_LOG_WARN("tls: mbedtls handshake failed: %s",
                             mbedtls_error_text(result).c_str());
            return fail();
        }
    }

    std::ptrdiff_t read(MutableBufferView destination) override {
        if (!done_ || failed_) {
            errno = EAGAIN;
            return -1;
        }
        for (;;) {
            const int result = mbedtls_ssl_read(&ssl_, destination.data(), destination.size());
            if (result > 0) {
                if (!drain()) {
                    return -1;
                }
                return result;
            }
            if (result == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
                // A close_notify is what a clean end of stream looks like, and 0 is how the
                // transport reports it.
                return 0;
            }
            if (result == MBEDTLS_ERR_SSL_WANT_READ || result == MBEDTLS_ERR_SSL_WANT_WRITE) {
                if (!drain()) {
                    return -1;
                }
                const int pumped = pump();
                if (pumped < 0) {
                    errno = ECONNRESET;
                    return -1;
                }
                if (pumped == 0) {
                    errno = EAGAIN;
                    return -1;
                }
                continue;
            }
            errno = ECONNRESET;
            return -1;
        }
    }

    std::ptrdiff_t write(BufferView source) override {
        if (!done_ || failed_) {
            errno = EAGAIN;
            return 0;
        }
        const int result = mbedtls_ssl_write(&ssl_, source.data(), source.size());
        if (result >= 0) {
            if (!drain()) {
                return -1;
            }
            return result;
        }
        if (result == MBEDTLS_ERR_SSL_WANT_READ || result == MBEDTLS_ERR_SSL_WANT_WRITE) {
            // Nothing accepted; the plaintext stays in the caller's backlog and the record
            // is already in the out buffer, which drain() below moves when there is room.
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
        return static_cast<std::ptrdiff_t>(before - pending_output());
    }

    std::size_t pending_output() const override { return out_.size() - out_offset_; }

    std::string peer_identity() const override {
        const mbedtls_x509_crt* peer = mbedtls_ssl_get_peer_cert(&ssl_);
        if (peer == nullptr) {
            return {};
        }
        return common_name_of(*peer);
    }

    // mbedTLS returns a pointer into its own handshake state, valid for the session's life;
    // the value is copied here so the seam's answer does not borrow the engine's storage.
    std::string negotiated_alpn() const override {
        const char* selected = mbedtls_ssl_get_alpn_protocol(&ssl_);
        if (selected == nullptr) {
            return {};
        }
        return std::string(selected);
    }

    // The serialized session is mbedTLS's own wire form, so the engine that reads it back is
    // also the one that decides what a usable session looks like. A session larger than the
    // seam's bound is dropped rather than truncated.
    //
    // mbedTLS 3.x lets a session be exported exactly once -- `mbedtls_ssl_get_session` marks
    // it exported and refuses a second call -- while this seam asks more than once (the
    // handshake callback wants both the answer to `resumed()` and the material, and the close
    // callback wants the material again). Capturing it once and handing the same copy back
    // keeps both callbacks consistent and keeps the engine's one-shot rule intact.
    std::string ensure_material() const {
        if (!material_ready_) {
            material_ready_ = true;
            material_ = serialized_session();
        }
        return material_;
    }

    std::string export_session() override {
        if (failed_ || !done_ || options_->role != Role::Client) {
            return {};
        }
        return ensure_material();
    }

    // Loading and installing a session is the client half of resumption. A refusal here --
    // material another version wrote, or a server that no longer holds the ticket key -- is
    // not an error: the handshake then runs in full.
    bool offer_session(std::string_view material) override {
        if (failed_ || done_ || material.empty() || options_->role != Role::Client) {
            return false;
        }
        if (material.size() > RPC_TLS_MAX_SESSION_MATERIAL) {
            return false;
        }
        mbedtls_ssl_session session;
        mbedtls_ssl_session_init(&session);
        const int loaded = mbedtls_ssl_session_load(
            &session, reinterpret_cast<const unsigned char*>(material.data()), material.size());
        if (loaded != 0) {
            mbedtls_ssl_session_free(&session);
            return false;
        }
        const int installed = mbedtls_ssl_set_session(&ssl_, &session);
        mbedtls_ssl_session_free(&session);
        if (installed != 0) {
            return false;
        }
        offered_.assign(material.data(), material.size());
        return true;
    }

    // Server: the ticket parse or session-id cache callback fired during the handshake, which is
    // what taking the abbreviated path means here. Client: a resumed handshake keeps the master
    // secret the offered session carried, while a full handshake derives a new one, so comparing
    // the serialized sessions outside the legacy session identifier answers the same question.
    //
    // The identifier itself has to be left out of the comparison: mbedTLS generates a fresh
    // 32-byte legacy session id whenever a client presents a ticket (RFC 5077 section 3.4) and
    // the server echoes it back, so that one field changes on every resumed handshake even
    // though the session -- master secret, ciphersuite, ticket -- is the one that was offered.
    bool resumed() const noexcept override {
        if (failed_ || !done_) {
            return false;
        }
        if (options_->role == Role::Server) {
            return resumed_;
        }
        if (offered_.empty()) {
            return false;
        }
        const std::string now = ensure_material();
        if (now.size() != offered_.size() || now.size() < SESSION_LEGACY_ID_END) {
            return false;
        }
        return now.substr(0, SESSION_LEGACY_ID_LENGTH_OFFSET) ==
                   offered_.substr(0, SESSION_LEGACY_ID_LENGTH_OFFSET) &&
               now.substr(SESSION_LEGACY_ID_END) == offered_.substr(SESSION_LEGACY_ID_END);
    }

    void shutdown() noexcept override {
        if (failed_) {
            return;
        }
        (void)mbedtls_ssl_close_notify(&ssl_);
        (void)drain();
    }

private:
    std::string serialized_session() const {
        mbedtls_ssl_session session;
        mbedtls_ssl_session_init(&session);
        if (mbedtls_ssl_get_session(&ssl_, &session) != 0) {
            mbedtls_ssl_session_free(&session);
            return {};
        }
        size_t length = 0;
        int result = mbedtls_ssl_session_save(&session, nullptr, 0, &length);
        if (length == 0 || length > RPC_TLS_MAX_SESSION_MATERIAL ||
            (result != 0 && result != MBEDTLS_ERR_SSL_BUFFER_TOO_SMALL)) {
            mbedtls_ssl_session_free(&session);
            return {};
        }
        std::string material(length, '\0');
        size_t written = 0;
        result = mbedtls_ssl_session_save(
            &session, reinterpret_cast<unsigned char*>(material.data()), material.size(), &written);
        mbedtls_ssl_session_free(&session);
        if (result != 0 || written == 0) {
            return {};
        }
        material.resize(written);
        return material;
    }

    // Always accepts: the bytes are ours now, and drain() is the only place that touches the
    // socket. Returning a short count here would only make mbedTLS retry inside a call the
    // reactor is not making.
    static int buffer_send(void* self, const unsigned char* data, size_t length) {
        auto* session = static_cast<MbedTlsSession*>(self);
        session->out_.append(reinterpret_cast<const char*>(data), length);
        return static_cast<int>(length);
    }

    static int buffer_recv(void* self, unsigned char* data, size_t length) {
        return static_cast<MbedTlsSession*>(self)->pull(data, length);
    }

    int pull(unsigned char* data, std::size_t length) {
        const std::size_t available = in_.size() - in_offset_;
        if (available == 0) {
            return MBEDTLS_ERR_SSL_WANT_READ;
        }
        const std::size_t taken = available < length ? available : length;
        std::memcpy(data, in_.data() + in_offset_, taken);
        in_offset_ += taken;
        if (in_offset_ == in_.size()) {
            in_.clear();
            in_offset_ = 0;
        }
        return static_cast<int>(taken);
    }

    HandshakeStatus fail() {
        failed_ = true;
        return HandshakeStatus::Failed;
    }

    // Moves whatever the peer already sent into the in buffer. > 0 bytes read, 0 nothing
    // available right now, -1 the socket is gone (errno says why).
    int pump() {
        std::uint8_t chunk[RPC_TLS_MAX_PLAINTEXT_RECORD];
        for (;;) {
            const std::ptrdiff_t received =
                internal::recv_socket_bytes(socket_.get(), chunk, sizeof(chunk));
            if (received > 0) {
                if (in_offset_ != 0) {
                    in_.erase(in_.begin(), in_.begin() + static_cast<std::ptrdiff_t>(in_offset_));
                    in_offset_ = 0;
                }
                in_.insert(in_.end(), chunk, chunk + static_cast<std::size_t>(received));
                return static_cast<int>(received);
            }
            if (received == 0) {
                // EOF without a close_notify is truncation, and during a handshake it means
                // the peer never authenticated. Both end the connection.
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

    // Pushes everything the engine owes towards the socket. False only for a broken socket:
    // EAGAIN keeps the remainder in out_ and pending_output() reports it.
    bool drain() {
        while (out_offset_ < out_.size()) {
            const char* data = out_.data() + out_offset_;
            const std::size_t remaining = out_.size() - out_offset_;
            const std::ptrdiff_t sent = internal::send_socket_bytes(
                socket_.get(), reinterpret_cast<const std::uint8_t*>(data), remaining);
            if (sent > 0) {
                out_offset_ += static_cast<std::size_t>(sent);
                continue;
            }
            if (sent < 0 && errno == EINTR) {
                continue;
            }
            if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                return true;
            }
            return false;
        }
        out_.clear();
        out_offset_ = 0;
        return true;
    }

    FdGuard socket_;
    const Options* options_;
    mbedtls_ssl_context ssl_{};
    // Ciphertext the engine produced and the socket has not taken yet.
    std::string out_;
    std::size_t out_offset_ = 0;
    // Ciphertext the peer sent and the engine has not consumed yet.
    std::vector<std::uint8_t> in_;
    std::size_t in_offset_ = 0;
    bool done_ = false;
    bool failed_ = false;
    // Server: a ticket or cached session id was accepted during the handshake.
    bool resumed_ = false;
    // Client: the material this connection offered, kept so the finished session can be
    // compared against it.
    std::string offered_;
    // Client: the engine's one-shot export, captured the first time it is asked for.
    mutable std::string material_;
    mutable bool material_ready_ = false;
};

// What the default verification would have done minus the hostname comparison: the chain is
// walked against the anchors the context installed and the name is never read. Installed on
// the configuration rather than on a session, because mbedtls_ssl_set_verify() writes through
// to the shared config and would turn the name check off for every session it builds.
//
// The flags are replaced, not extended: the engine records the name mismatch in the same
// `flags` word it then hands over, so an additive callback would still fail the handshake --
// the walk below has to be the whole verdict.
int verify_chain_only(void* data, mbedtls_x509_crt* crt, int depth, std::uint32_t* flags) {
    if (depth != 0) {
        // Called once per certificate; the leaf's walk below covers the rest, so a second pass
        // would only report the same fault twice.
        *flags = 0;
        return 0;
    }
    auto* anchors = static_cast<mbedtls_x509_crt*>(data);
    std::uint32_t verdict = 0;
    if (mbedtls_x509_crt_verify(crt, anchors, nullptr, nullptr, &verdict, nullptr, nullptr) != 0 &&
        verdict == 0) {
        verdict = MBEDTLS_X509_BADCERT_OTHER;
    }
    *flags = verdict;
    return 0;
}

class MbedTlsContext final : public Context {
public:
    explicit MbedTlsContext(Options options) : options_(std::move(options)) {
        mbedtls_ssl_config_init(&config_);
        mbedtls_x509_crt_init(&certificate_);
        mbedtls_x509_crt_init(&trusted_ca_);
        mbedtls_pk_init(&private_key_);
        mbedtls_entropy_init(&entropy_);
        mbedtls_ctr_drbg_init(&drbg_);
#if defined(MBEDTLS_SSL_SESSION_TICKETS) && defined(MBEDTLS_SSL_TICKET_C) && \
    defined(MBEDTLS_SSL_CACHE_C)
        mbedtls_ssl_ticket_init(&ticket_ctx_);
        mbedtls_ssl_cache_init(&cache_ctx_);
#endif
        build();
    }

    ~MbedTlsContext() override {
        mbedtls_ctr_drbg_free(&drbg_);
        mbedtls_entropy_free(&entropy_);
        mbedtls_pk_free(&private_key_);
        mbedtls_x509_crt_free(&trusted_ca_);
        mbedtls_x509_crt_free(&certificate_);
        mbedtls_ssl_config_free(&config_);
#if defined(MBEDTLS_SSL_SESSION_TICKETS) && defined(MBEDTLS_SSL_TICKET_C) && \
    defined(MBEDTLS_SSL_CACHE_C)
        mbedtls_ssl_ticket_free(&ticket_ctx_);
        mbedtls_ssl_cache_free(&cache_ctx_);
#endif
    }

    MbedTlsContext(const MbedTlsContext&) = delete;
    MbedTlsContext& operator=(const MbedTlsContext&) = delete;

    std::unique_ptr<Session> create(FdGuard socket) override {
        auto session = std::make_unique<MbedTlsSession>(&config_, &options_, std::move(socket));
        if (!session->ok()) {
            return nullptr;
        }
        return session;
    }

    const Capabilities& capabilities() const noexcept override { return capabilities_; }

    std::string_view provider() const noexcept override { return "mbedtls"; }

    bool valid() const noexcept { return valid_; }

    // Why build() stopped: OK when it did not, INVALID_ARGUMENT for a ticket_key file that could
    // not be used, NOT_SUPPORTED when this build of the library lacks the pieces.
    ErrorCode build_error() const noexcept { return build_error_; }

private:
    void build() {
        static const char kPersonalisation[] = "tinyrpc-tls";
        if (mbedtls_ctr_drbg_seed(&drbg_, mbedtls_entropy_func, &entropy_,
                                  reinterpret_cast<const unsigned char*>(kPersonalisation),
                                  sizeof(kPersonalisation) - 1) != 0) {
            return;
        }
        const int endpoint =
            options_.role == Role::Client ? MBEDTLS_SSL_IS_CLIENT : MBEDTLS_SSL_IS_SERVER;
        if (mbedtls_ssl_config_defaults(&config_, endpoint, MBEDTLS_SSL_TRANSPORT_STREAM,
                                        MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
            return;
        }
        mbedtls_ssl_conf_rng(&config_, mbedtls_ctr_drbg_random, &drbg_);

        if (!options_.certificate_chain.empty()) {
            if (mbedtls_x509_crt_parse_file(&certificate_, options_.certificate_chain.c_str()) !=
                0) {
                TINYRPC_LOG_WARN("tls: cannot load certificate chain %s",
                                 options_.certificate_chain.c_str());
                return;
            }
        }
        if (!options_.private_key.empty()) {
            // No passphrase and no RNG: an encrypted key is refused rather than prompted for,
            // because a server that cannot start without console input cannot be restarted
            // unattended.
            if (mbedtls_pk_parse_keyfile(&private_key_, options_.private_key.c_str(), nullptr,
                                         nullptr, nullptr) != 0) {
                TINYRPC_LOG_WARN("tls: cannot load private key %s", options_.private_key.c_str());
                return;
            }
        }
        if (!options_.trusted_ca.empty()) {
            if (mbedtls_x509_crt_parse_file(&trusted_ca_, options_.trusted_ca.c_str()) != 0) {
                TINYRPC_LOG_WARN("tls: cannot load trust anchors %s", options_.trusted_ca.c_str());
                return;
            }
            mbedtls_ssl_conf_ca_chain(&config_, &trusted_ca_, nullptr);
        }
        if (!options_.certificate_chain.empty() && !options_.private_key.empty()) {
            if (mbedtls_ssl_conf_own_cert(&config_, &certificate_, &private_key_) != 0) {
                TINYRPC_LOG_WARN("tls: private key does not match the certificate");
                return;
            }
        }

        const bool demands_peer_certificate = options_.role == Role::Server
                                                  ? options_.require_client_certificate
                                                  : options_.verify_peer;
        mbedtls_ssl_conf_authmode(&config_, demands_peer_certificate ? MBEDTLS_SSL_VERIFY_REQUIRED
                                                                     : MBEDTLS_SSL_VERIFY_NONE);
        if (options_.role == Role::Client && options_.verify_peer && !options_.verify_hostname) {
            // The client was told to check the chain and not the name -- an IP literal, or a
            // certificate whose SAN cannot express the address it is reached on.
            mbedtls_ssl_conf_verify(&config_, &verify_chain_only, &trusted_ca_);
        }

#if defined(MBEDTLS_SSL_PROTO_TLS1_3)
        mbedtls_ssl_conf_min_tls_version(&config_, options_.min_version == Version::Tls13
                                                       ? MBEDTLS_SSL_VERSION_TLS1_3
                                                       : MBEDTLS_SSL_VERSION_TLS1_2);
#else
        if (options_.min_version == Version::Tls13) {
            return;  // the gate in build_context already refused this; belt and braces
        }
        mbedtls_ssl_conf_min_tls_version(&config_, MBEDTLS_SSL_VERSION_TLS1_2);
#endif

        if (!options_.alpn.empty()) {
            alpn_storage_ = options_.alpn;
            for (std::string& name : alpn_storage_) {
                alpn_pointers_.push_back(name.data());
            }
            alpn_pointers_.push_back(nullptr);
            // mbedTLS keeps the pointer array, not a copy, so the storage above outlives it.
            mbedtls_ssl_conf_alpn_protocols(&config_, alpn_pointers_.data());
        }

#if defined(MBEDTLS_SSL_SESSION_TICKETS) && defined(MBEDTLS_SSL_TICKET_C) && \
    defined(MBEDTLS_SSL_CACHE_C)
        if (options_.role == Role::Server) {
            if (mbedtls_ssl_ticket_setup(&ticket_ctx_, mbedtls_ctr_drbg_random, &drbg_,
                                         MBEDTLS_CIPHER_AES_256_GCM,
                                         RPC_TLS_SERVER_SESSION_LIFETIME_SECONDS) != 0) {
                TINYRPC_LOG_WARN("tls: mbedtls could not set up the session ticket context");
                return;
            }
            if (!options_.ticket_key.empty()) {
                const auto key = detail::read_ticket_key(options_.ticket_key);
                if (!key) {
                    build_error_ = key.error();
                    return;
                }
                // mbedTLS names a ticket key with four bytes and owns the AES key: the first
                // four bytes of the shared name and the AES field of the shared file.
                const int rotated = mbedtls_ssl_ticket_rotate(
                    &ticket_ctx_, key.value().name.data(), detail::TICKET_KEY_NAME_BYTES,
                    key.value().aes_key.data(), detail::TICKET_KEY_AES_BYTES,
                    RPC_TLS_SERVER_SESSION_LIFETIME_SECONDS);
                if (rotated != 0) {
                    TINYRPC_LOG_WARN("tls: mbedtls refused the ticket_key file %s: %s",
                                     options_.ticket_key.c_str(),
                                     mbedtls_error_text(rotated).c_str());
                    build_error_ = ErrorCode::INVALID_ARGUMENT;
                    return;
                }
            }
            // Providing the callbacks is what turns tickets on for a server.
            mbedtls_ssl_conf_session_tickets_cb(&config_, &ticket_write_cb, &ticket_parse_cb,
                                                &ticket_ctx_);
            mbedtls_ssl_cache_set_timeout(
                &cache_ctx_, static_cast<int>(RPC_TLS_SERVER_SESSION_LIFETIME_SECONDS));
            mbedtls_ssl_cache_set_max_entries(
                &cache_ctx_, static_cast<int>(RPC_TLS_SERVER_SESSION_CACHE_MAX_ENTRIES));
            mbedtls_ssl_conf_session_cache(&config_, &cache_ctx_, &cache_get_cb,
                                           &mbedtls_ssl_cache_set);
        }
#if defined(MBEDTLS_SSL_CLI_C)
        else {
            mbedtls_ssl_conf_session_tickets(&config_, MBEDTLS_SSL_SESSION_TICKETS_ENABLED);
        }
#endif
#else
        if (!options_.ticket_key.empty()) {
            build_error_ = ErrorCode::NOT_SUPPORTED;
            return;
        }
#endif

        valid_ = true;
    }

    Options options_;
    mbedtls_ssl_config config_{};
    mbedtls_x509_crt certificate_{};
    mbedtls_x509_crt trusted_ca_{};
    mbedtls_pk_context private_key_{};
    mbedtls_entropy_context entropy_{};
    mbedtls_ctr_drbg_context drbg_{};
    std::vector<std::string> alpn_storage_;
    std::vector<const char*> alpn_pointers_;
#if defined(MBEDTLS_SSL_SESSION_TICKETS) && defined(MBEDTLS_SSL_TICKET_C) && \
    defined(MBEDTLS_SSL_CACHE_C)
    mbedtls_ssl_ticket_context ticket_ctx_{};
    mbedtls_ssl_cache_context cache_ctx_{};
#endif
    Capabilities capabilities_ = mbedtls_capabilities();
    ErrorCode build_error_ = ErrorCode::OK;
    bool valid_ = false;
};

}  // namespace

namespace {

// Builds the context the doorway below hands out. Everything above this line is ordinary
// C++ over the seam; everything below is the C ABI the registry speaks.
Expected<std::shared_ptr<Context>> build_context(const Options& options) {
    const Capabilities capabilities = mbedtls_capabilities();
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
    // Same verdict as the configuration path and the OpenSSL provider: a client that checks
    // the chain without checking the name is the mismatch verification exists to catch.
    if (options.role == Role::Client && options.verify_peer && options.verify_hostname &&
        options.server_name.empty()) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    if (options.require_client_certificate && options.trusted_ca.empty()) {
        return ErrorCode::INVALID_ARGUMENT;
    }

    auto context = std::make_shared<MbedTlsContext>(options);
    if (!context->valid()) {
        // A ticket_key file that could not be read is the caller's file to fix, not an internal
        // error; everything else build() refuses stays INTERNAL_ERROR as before.
        return context->build_error() != ErrorCode::OK ? context->build_error()
                                                       : ErrorCode::INTERNAL_ERROR;
    }
    return std::shared_ptr<Context>(std::move(context));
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
    // Read so the refusal in build_context can name it; nothing below uses it.
    options.ticket_key = config.ticket_key != nullptr ? config.ticket_key : "";
    if (config.alpn != nullptr) {
        for (const char* const* name = config.alpn; *name != nullptr; ++name) {
            options.alpn.emplace_back(*name);
        }
    }
    return options;
}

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
            "mbedtls refused the configuration: " + std::string(tinyrpc::to_string(built.error())));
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
        set_error(error, error_len, "mbedtls could not create a session");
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

// The three session-material calls below answer "nothing" rather than being absent: the ABI
// shape is the same for every provider, and a session that cannot resume is a session whose
// material is empty. mbedTLS is here because it cannot report whether a finished handshake
// resumed, not because the functions were left unwritten.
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

extern "C" const tinyrpc_tls_provider_v1* tinyrpc_tls_provider_mbedtls_v1(void) {
    static const tinyrpc_tls_provider_v1 provider = {
        TINYRPC_TLS_ABI_VERSION,
        "mbedtls",
        {
            1U,
#if defined(MBEDTLS_SSL_PROTO_TLS1_3)
            static_cast<unsigned int>(1),
#else
            0U,
#endif
            1U,
            1U,
            1U,
#if defined(MBEDTLS_SSL_SESSION_TICKETS) && defined(MBEDTLS_SSL_TICKET_C) && \
    defined(MBEDTLS_SSL_CACHE_C)
            1U,
            1U,
#else
            0U,
            0U,
#endif
        },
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
