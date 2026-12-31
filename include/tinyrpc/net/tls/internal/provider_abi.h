#ifndef TINYRPC_NET_TLS_PROVIDER_ABI_H
#define TINYRPC_NET_TLS_PROVIDER_ABI_H

/*
 * The ABI between this library and a TLS backend.
 *
 * Deliberately C, and deliberately free of any backend header: the code that loads a
 * provider sees `void*` handles and function pointers, never `SSL*`, never
 * `mbedtls_ssl_*`, and never an `#include <openssl/...>`. Two consequences follow, and both
 * are the point:
 *
 *   * A backend is an archive that gets linked in, not a dependency the core compiles
 *     against. Which providers a binary carries is decided by what the linker pulled in,
 *     and the choice between them is made at run time by name.
 *   * Adding a third backend touches no core file: it exports one symbol of the shape at
 *     the bottom of this header and the registry finds it.
 *
 * Handles are opaque. Nothing outside a provider may allocate, inspect or free them; the
 * provider's own functions are the only way in.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ABI version. Version 2 appended `verify_hostname` to the configuration struct; the field
 * sits past everything a version 1 provider reads, so such a provider still works and simply
 * keeps comparing names. Version 3 removed `handshake_timeout_ms`, a slot neither backend
 * ever read: the deadline belongs to the connection layer that owns the socket, not to a
 * record layer. Removing a field from the middle moves every field after it, so a provider
 * built against version 1 or 2 is refused rather than read through a layout its struct does
 * not have.
 *
 * The session material functions at the bottom of the provider struct were appended while
 * version 3 was still the only shape in the tree and nothing had shipped, so they carry no
 * number of their own: a version names a layout someone could have built against, and no
 * release has handed one out. Appending at the end is what makes the shape a single one
 * rather than a choice between two.
 */
#define TINYRPC_TLS_ABI_VERSION 3u
#define TINYRPC_TLS_ABI_VERSION_MIN 3u

/* Roles and protocol floors as integers, so the ABI does not inherit an enum layout. */
#define TINYRPC_TLS_ROLE_SERVER 0
#define TINYRPC_TLS_ROLE_CLIENT 1

#define TINYRPC_TLS_VERSION_12 0
#define TINYRPC_TLS_VERSION_13 1

/* Handshake result. Anything else is a failure. */
#define TINYRPC_TLS_HANDSHAKE_IN_PROGRESS 0
#define TINYRPC_TLS_HANDSHAKE_DONE 1
#define TINYRPC_TLS_HANDSHAKE_FAILED (-1)

// NOLINTNEXTLINE(modernize-use-using)
typedef struct tinyrpc_tls_caps_v1 {
    unsigned int tls12;
    unsigned int tls13;
    unsigned int client_certificate;
    unsigned int alpn;
    unsigned int sni;
    unsigned int session_reuse;
    /*
     * Whether a context from this provider can wrap tickets in a key the deployment supplies
     * (`ticket_key`), so a ticket outlives the process. Appended for the same reason the field
     * above it was: a provider that never read it is one that cannot install such a key, which
     * is exactly what 0 says.
     */
    unsigned int session_ticket_key;
} tinyrpc_tls_caps_v1;

// NOLINTNEXTLINE(modernize-use-using)
typedef struct tinyrpc_tls_config_v1 {
    int role;
    /* PEM paths; NULL or "" means "not configured". */
    const char* certificate_chain;
    const char* private_key;
    const char* trusted_ca;
    int require_client_certificate;
    int verify_peer;
    int min_version;
    /* NULL terminated, most wanted first. */
    const char* const* alpn;
    const char* server_name;
    /*
     * Whether a verifying client also compares `server_name` against the certificate.
     * Appended in ABI 2; a provider built against ABI 1 never reads it and keeps comparing
     * names, which is the fail-closed direction — it would refuse a chain-only client rather
     * than accept an unchecked one.
     */
    int verify_hostname;
    /*
     * Server side: a file holding one 80-byte ticket key written as one line of 160 hex
     * characters (16-byte name, 32-byte AES key, 32-byte HMAC key). Appended for the same
     * reason the field above was: a provider that never reads it keeps the engine's own
     * per-process key, which is what it did before the field existed. An engine that cannot
     * install such a key must say so rather than accept the path and ignore it.
     */
    const char* ticket_key;
} tinyrpc_tls_config_v1;

/*
 * One provider.
 *
 * Error convention, because a C ABI has no Expected: a function that can fail writes a
 * human readable reason into `error` when it is not NULL and returns NULL / -1. The text is
 * for the log; the caller's decision is always "startup failed" or "drop the connection",
 * never something that depends on the wording.
 *
 * read/write follow the contract of the C++ seam above them: read returns > 0 bytes, 0 when
 * the peer closed cleanly, and -1 with errno EAGAIN when there is nothing to hand over yet;
 * write returns >= 0 bytes accepted.
 */
// NOLINTNEXTLINE(modernize-use-using)
typedef struct tinyrpc_tls_provider_v1 {
    unsigned int abi_version;
    const char* name;
    tinyrpc_tls_caps_v1 caps;

    void* (*context_new)(const tinyrpc_tls_config_v1* config, char* error, size_t error_len);
    void (*context_free)(void* context);

    void* (*session_new)(void* context, uintptr_t socket_handle, char* error, size_t error_len);
    void (*session_free)(void* session);

    int (*handshake)(void* session);
    long (*read)(void* session, unsigned char* destination, size_t length);
    long (*write)(void* session, const unsigned char* source, size_t length);
    long (*flush_pending)(void* session);
    size_t (*pending_output)(void* session);
    /* Writes the peer name into `out` and returns its length, 0 when there is none. */
    size_t (*peer_identity)(void* session, char* out, size_t length);
    void (*shutdown)(void* session);
    /*
     * The application protocol ALPN settled on, written into `out` and
     * returned as its length; 0 when the handshake is not finished, the peer offered no ALPN,
     * or the two ends agreed on nothing. Empty is a real answer, not an error: a port that
     * serves one protocol does not need the negotiation to have happened.
     */
    size_t (*negotiated_alpn)(void* session, char* out, size_t length);
    /*
     * Session material, appended at the end for the same reason `verify_hostname` was: a
     * provider that never read these three still answers everything above them correctly.
     *
     * session_export returns the size of the material this session can hand to a later
     * connection, and copies it out only when `out` is non-NULL and `length` is that size or
     * more; 0 means "nothing to reuse", which is also the answer from an engine that cannot
     * resume at all. A caller asks once with a null buffer to learn the size, then once with a
     * buffer of exactly that size.
     *
     * session_import offers material from an earlier handshake and returns 1 when the engine
     * took it, 0 otherwise. A refusal is not an error: the handshake then runs in full.
     *
     * session_reused reports whether the handshake that finished resumed, as 0 or 1; 0 before
     * it finished, and 0 from an engine that has no way to tell.
     */
    size_t (*session_export)(void* session, unsigned char* out, size_t length);
    int (*session_import)(void* session, const unsigned char* source, size_t length);
    int (*session_reused)(void* session);
} tinyrpc_tls_provider_v1;

/*
 * TLS providers are linked as static archives, so no export attributes are
 * needed. Which provider archives are linked determines availability; the
 * registry only needs to know whether the toolchain has GNU weak symbols or
 * has to use MSVC's linker alternatename fallback for missing providers.
 */
#if defined(_MSC_VER)
#define TINYRPC_TLS_HAS_WEAK_SYMBOLS 0
#elif defined(__GNUC__) || defined(__clang__)
#define TINYRPC_TLS_HAS_WEAK_SYMBOLS 1
#else
#define TINYRPC_TLS_HAS_WEAK_SYMBOLS 0
#endif

/*
 * The single symbol a backend archive exports. It returns a pointer to a static descriptor
 * whose `abi_version` must equal TINYRPC_TLS_ABI_VERSION; a mismatch is refused instead of
 * being read through a struct that may have grown a field.
 */
// NOLINTNEXTLINE(modernize-use-using, modernize-redundant-void-arg)
typedef const tinyrpc_tls_provider_v1* (*tinyrpc_tls_entry_v1)(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TINYRPC_NET_TLS_PROVIDER_ABI_H */
