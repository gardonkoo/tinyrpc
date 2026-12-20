#ifndef TINYRPC_NET_INTERNAL_TLS_SOCKET_IO_HOOK_HPP
#define TINYRPC_NET_INTERNAL_TLS_SOCKET_IO_HOOK_HPP

#include "tinyrpc/net/internal/io_backend.hpp"

#if defined(TINYRPC_IO_WINSOCK)

#include <cstddef>
#include <cstdint>

namespace tinyrpc::net::internal {

// The IOCP driver owns the socket buffers, so a TLS provider must not touch the
// Winsock handle directly. While the driver calls a TLS transport, it installs
// this thread-local hook; the provider's socket helpers then take ciphertext
// from the completed read buffer and hand produced ciphertext to the driver's
// overlapped write queue.
struct TlsSocketIoHook {
    std::uintptr_t fd = 0;
    std::ptrdiff_t (*recv)(void* context, std::uint8_t* destination,
                           std::size_t capacity) = nullptr;
    std::ptrdiff_t (*send)(void* context, const std::uint8_t* source, std::size_t length) = nullptr;
    void* context = nullptr;
};

inline thread_local const TlsSocketIoHook* tls_socket_io_hook = nullptr;

class TlsSocketIoHookScope {
public:
    explicit TlsSocketIoHookScope(const TlsSocketIoHook& hook) noexcept
        : previous_(tls_socket_io_hook) {
        tls_socket_io_hook = &hook;
    }

    ~TlsSocketIoHookScope() { tls_socket_io_hook = previous_; }

    TlsSocketIoHookScope(const TlsSocketIoHookScope&) = delete;
    TlsSocketIoHookScope& operator=(const TlsSocketIoHookScope&) = delete;

private:
    const TlsSocketIoHook* previous_;
};

}  // namespace tinyrpc::net::internal

#endif  // defined(TINYRPC_IO_WINSOCK)

#endif  // TINYRPC_NET_INTERNAL_TLS_SOCKET_IO_HOOK_HPP
