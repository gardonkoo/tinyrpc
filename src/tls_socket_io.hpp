#ifndef TINYRPC_TLS_SOCKET_IO_HPP
#define TINYRPC_TLS_SOCKET_IO_HPP

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "tinyrpc/net/internal/tls_socket_io_hook.hpp"
#include "tinyrpc/net/socket.hpp"

namespace tinyrpc::tls::internal {

#if defined(TINYRPC_IO_WINSOCK)
inline void set_errno_from_winsock_error(int error) noexcept {
    switch (error) {
        case WSAEWOULDBLOCK:
        case WSAEINPROGRESS:
            errno = EAGAIN;
            break;
        case WSAEINTR:
            errno = EINTR;
            break;
        case WSAECONNRESET:
        case WSAECONNABORTED:
        case WSAENOTCONN:
        case WSAESHUTDOWN:
            errno = ECONNRESET;
            break;
        case WSAETIMEDOUT:
            errno = ETIMEDOUT;
            break;
        default:
            errno = EIO;
            break;
    }
}
#endif

// TLS sessions speak the same C-style contract as Transport: negative results set
// errno so callers can distinguish retryable reads/writes from a broken socket.
inline std::ptrdiff_t recv_socket_bytes(NativeSocket socket, std::uint8_t* destination,
                                        std::size_t capacity) noexcept {
#if defined(TINYRPC_IO_WINSOCK)
    const auto* hook = tinyrpc::net::internal::tls_socket_io_hook;
    if (hook != nullptr && hook->recv != nullptr &&
        hook->fd == static_cast<std::uintptr_t>(socket)) {
        return hook->recv(hook->context, destination, capacity);
    }
    const std::size_t max_length = static_cast<std::size_t>((std::numeric_limits<int>::max)());
    if (capacity > max_length) {
        capacity = max_length;
    }
#endif
    const std::ptrdiff_t received = tinyrpc::recv_socket(socket, destination, capacity);
#if defined(TINYRPC_IO_WINSOCK)
    if (received < 0) {
        set_errno_from_winsock_error(::WSAGetLastError());
    }
#endif
    return received;
}

inline std::ptrdiff_t send_socket_bytes(NativeSocket socket, const std::uint8_t* source,
                                        std::size_t size) noexcept {
#if defined(TINYRPC_IO_WINSOCK)
    const auto* hook = tinyrpc::net::internal::tls_socket_io_hook;
    if (hook != nullptr && hook->send != nullptr &&
        hook->fd == static_cast<std::uintptr_t>(socket)) {
        return hook->send(hook->context, source, size);
    }
    const std::size_t max_length = static_cast<std::size_t>((std::numeric_limits<int>::max)());
    if (size > max_length) {
        size = max_length;
    }
#endif
    const std::ptrdiff_t sent = tinyrpc::send_socket(socket, source, size);
#if defined(TINYRPC_IO_WINSOCK)
    if (sent < 0) {
        set_errno_from_winsock_error(::WSAGetLastError());
    }
#endif
    return sent;
}

}  // namespace tinyrpc::tls::internal

#endif  // TINYRPC_TLS_SOCKET_IO_HPP