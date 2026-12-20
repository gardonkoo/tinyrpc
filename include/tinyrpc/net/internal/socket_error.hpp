#ifndef TINYRPC_NET_SOCKET_ERROR_HPP
#define TINYRPC_NET_SOCKET_ERROR_HPP

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/net/internal/io_backend.hpp"

#if defined(TINYRPC_IO_WINSOCK)
#include "tinyrpc/net/internal/winsock_headers.hpp"
#else
#include <cerrno>
#endif

namespace tinyrpc::net::internal {

// Winsock functions return -1 on failure; the macro with this value is
// undefined above so ErrorCode::SOCKET_IO_ERROR stays spellable.
inline constexpr int NATIVE_SOCKET_ERROR = -1;

// Returns the native socket error code from the most recent failed call.
inline int last_socket_error() noexcept {
#if defined(TINYRPC_IO_WINSOCK)
    return ::WSAGetLastError();
#else
    return errno;
#endif
}

// Translates a platform socket error into the framework error vocabulary. The
// mapping keeps retryable conditions (WOULD_BLOCK), peer-closed conditions and
// address failures distinct so higher layers can make the same decisions on
// every platform.
inline ErrorCode map_socket_error(int error) noexcept {
    if (error == 0) {
        return ErrorCode::OK;
    }

#if defined(TINYRPC_IO_WINSOCK)
    switch (error) {
        case WSAEWOULDBLOCK:
        case WSAEINPROGRESS:
            return ErrorCode::WOULD_BLOCK;
        case WSAEINTR:
            return ErrorCode::IO_ERROR;
        case WSAECONNRESET:
        case WSAECONNABORTED:
        case WSAENOTCONN:
        case WSAESHUTDOWN:
            return ErrorCode::CONNECTION_CLOSED;
        case WSAETIMEDOUT:
            return ErrorCode::CONNECTION_TIMEOUT;
        case WSAEADDRINUSE:
            return ErrorCode::ADDRESS_IN_USE;
        case WSAEADDRNOTAVAIL:
        case WSAEINVAL:
            return ErrorCode::ADDRESS_INVALID;
        case WSAENOBUFS:
        case WSAEMFILE:
            return ErrorCode::RESOURCE_EXHAUSTED;
        default:
            return ErrorCode::SOCKET_IO_ERROR;
    }
#else
    switch (error) {
        case EAGAIN:
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
        case EWOULDBLOCK:
#endif
#if defined(EINPROGRESS) && EINPROGRESS != EAGAIN
        case EINPROGRESS:
#endif
            return ErrorCode::WOULD_BLOCK;
        case EINTR:
            return ErrorCode::IO_ERROR;
        case ECONNRESET:
        case ECONNABORTED:
        case ENOTCONN:
        case EPIPE:
            return ErrorCode::CONNECTION_CLOSED;
        case ETIMEDOUT:
            return ErrorCode::CONNECTION_TIMEOUT;
        case EADDRINUSE:
            return ErrorCode::ADDRESS_IN_USE;
        case EADDRNOTAVAIL:
        case EINVAL:
            return ErrorCode::ADDRESS_INVALID;
        case ENOBUFS:
        case EMFILE:
            return ErrorCode::RESOURCE_EXHAUSTED;
        default:
            return ErrorCode::SOCKET_IO_ERROR;
    }
#endif
}

inline ErrorCode last_socket_error_code() noexcept {
    return map_socket_error(last_socket_error());
}

}  // namespace tinyrpc::net::internal

#endif  // TINYRPC_NET_SOCKET_ERROR_HPP