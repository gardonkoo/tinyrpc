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

#ifdef __cplusplus
extern "C" {
#endif

#define TINYRPC_TLS_ABI_VERSION 1u

/* Roles and protocol floors as integers, so the ABI does not inherit an enum layout. */
#define TINYRPC_TLS_ROLE_SERVER 0
#define TINYRPC_TLS_ROLE_CLIENT 1

#define TINYRPC_TLS_VERSION_12 0
#define TINYRPC_TLS_VERSION_13 1

/* Handshake result. Anything else is a failure. */
#define TINYRPC_TLS_HANDSHAKE_IN_PROGRESS 0
#define TINYRPC_TLS_HANDSHAKE_DONE 1
#define TINYRPC_TLS_HANDSHAKE_FAILED (-1)

typedef struct tinyrpc_tls_caps_v1 {
    unsigned int tls12;
    unsigned int tls13;
    unsigned int client_certificate;
    unsigned int alpn;
    unsigned int sni;
    unsigned int session_reuse;
} tinyrpc_tls_caps_v1;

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
    unsigned int handshake_timeout_ms;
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
typedef struct tinyrpc_tls_provider_v1 {
    unsigned int abi_version;
    const char* name;
    tinyrpc_tls_caps_v1 caps;

    void* (*context_new)(const tinyrpc_tls_config_v1* config, char* error, size_t error_len);
    void (*context_free)(void* context);

    void* (*session_new)(void* context, int fd, char* error, size_t error_len);
    void (*session_free)(void* session);

    int (*handshake)(void* session);
    long (*read)(void* session, unsigned char* destination, size_t length);
    long (*write)(void* session, const unsigned char* source, size_t length);
    long (*flush_pending)(void* session);
    size_t (*pending_output)(void* session);
    /* Writes the peer name into `out` and returns its length, 0 when there is none. */
    size_t (*peer_identity)(void* session, char* out, size_t length);
    void (*shutdown)(void* session);
} tinyrpc_tls_provider_v1;

/*
 * The single symbol a backend archive exports. It returns a pointer to a static descriptor
 * whose `abi_version` must equal TINYRPC_TLS_ABI_VERSION; a mismatch is refused instead of
 * being read through a struct that may have grown a field.
 */
typedef const tinyrpc_tls_provider_v1* (*tinyrpc_tls_entry_v1)(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TINYRPC_NET_TLS_PROVIDER_ABI_H */
