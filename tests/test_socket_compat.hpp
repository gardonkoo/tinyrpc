#ifndef TINYRPC_TESTS_TEST_SOCKET_COMPAT_HPP
#define TINYRPC_TESTS_TEST_SOCKET_COMPAT_HPP

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <utility>

#include "tinyrpc/net/internal/winsock.hpp"
#include "tinyrpc/net/socket.hpp"

#if defined(TINYRPC_IO_WINSOCK)
#if defined(__CYGWIN__)
#include <unistd.h>
#else
#include <process.h>

#if !defined(_SSIZE_T_DEFINED)
#define _SSIZE_T_DEFINED
using ssize_t = SSIZE_T;
#endif
#endif
#endif

namespace tinyrpc::test {

#if defined(TINYRPC_IO_WINSOCK)
using PollFd = WSAPOLLFD;

inline int poll(PollFd* descriptors, std::size_t count, int timeout_ms) {
    return ::WSAPoll(descriptors, static_cast<ULONG>(count), timeout_ms);
}

inline void set_errno_from_wsa(int error) {
    if (error == WSAEWOULDBLOCK) {
        errno = EAGAIN;
    } else if (error == WSAEINTR) {
        errno = EINTR;
    } else {
        errno = error;
    }
}

inline void set_socket_error(int posix_code) {
    errno = posix_code;
    int wsa = posix_code;
    switch (posix_code) {
        case EINTR:
            wsa = WSAEINTR;
            break;
        case EAGAIN:
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
        case EWOULDBLOCK:
#endif
            wsa = WSAEWOULDBLOCK;
            break;
        case ECONNRESET:
            wsa = WSAECONNRESET;
            break;
        case ECONNABORTED:
            wsa = WSAECONNABORTED;
            break;
        case ENOTCONN:
            wsa = WSAENOTCONN;
            break;
        case ETIMEDOUT:
            wsa = WSAETIMEDOUT;
            break;
        case EBADF:
            wsa = WSAENOTSOCK;
            break;
        default:
            break;
    }
    ::WSASetLastError(wsa);
}

inline std::ptrdiff_t send_bytes(NativeSocket fd, const void* data, std::size_t size,
                                 int flags = 0) {
    if (size == 0) {
        return 0;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (;;) {
        const int sent = ::send(fd, static_cast<const char*>(data), static_cast<int>(size), flags);
        if (sent != SOCKET_ERROR) {
            return sent;
        }
        const int error = ::WSAGetLastError();
        if ((error == WSAEWOULDBLOCK || error == WSAEINTR) &&
            std::chrono::steady_clock::now() < deadline) {
            if (wait_socket_ready(fd, false, true, 50) > 0 || error == WSAEINTR) {
                continue;
            }
            continue;
        }
        set_errno_from_wsa(error);
        return -1;
    }
}

inline std::ptrdiff_t recv_bytes(NativeSocket fd, void* data, std::size_t size, int flags = 0) {
    if (size == 0) {
        return 0;
    }
    const int received = ::recv(fd, static_cast<char*>(data), static_cast<int>(size), flags);
    if (received == SOCKET_ERROR) {
        set_errno_from_wsa(::WSAGetLastError());
    }
    return received;
}

inline void shutdown_both(NativeSocket fd) {
    (void)::shutdown(fd, SD_BOTH);
}
#else
using PollFd = pollfd;

inline int poll(PollFd* descriptors, std::size_t count, int timeout_ms) {
    return ::poll(descriptors, static_cast<nfds_t>(count), timeout_ms);
}

inline std::ptrdiff_t send_bytes(NativeSocket fd, const void* data, std::size_t size,
                                 int flags = 0) {
    return ::send(fd, data, size, flags);
}

inline std::ptrdiff_t recv_bytes(NativeSocket fd, void* data, std::size_t size, int flags = 0) {
    return ::recv(fd, data, size, flags);
}

inline void shutdown_both(NativeSocket fd) {
    (void)::shutdown(fd, SHUT_RDWR);
}

inline void set_socket_error(int posix_code) {
    errno = posix_code;
}
#endif

inline bool socket_pair(NativeSocket& first, NativeSocket& second) {
    const Expected<void> winsock = ::tinyrpc::net::internal::ensure_winsock();
    if (!winsock.has_value()) {
        return false;
    }
    auto listener = create_tcp_listener("127.0.0.1", 0);
    if (!listener.has_value()) {
        return false;
    }
    const auto port = bound_port(listener->get());
    if (!port.has_value()) {
        return false;
    }
    auto client = connect_tcp("127.0.0.1", port.value(), 3000);
    if (!client.has_value()) {
        return false;
    }
    if (wait_socket_ready(listener->get(), true, false, 3000) <= 0) {
        return false;
    }
    auto server = accept_socket(listener->get());
    if (!server.has_value()) {
        return false;
    }
    first = client->release();
    second = server->release();
    return true;
}

// Whether this host can open an IPv6 socket at all. A case that needs a real v6
// loopback guards on the stronger check; this one only tells a build that cannot create
// the socket from one that can.
inline bool supports_ipv6() {
    if (!::tinyrpc::net::internal::ensure_winsock().has_value()) {
        return false;
    }
    return create_tcp_socket(AF_INET6).has_value();
}

// Whether this host can serve on the IPv6 loopback, not merely create a v6 socket: a
// container with the module off answers the first question and fails the second.
inline bool has_ipv6_loopback() {
    if (!supports_ipv6()) {
        return false;
    }
    return create_tcp_listener("::1", 0).has_value();
}

inline void close_socket(NativeSocket& fd) {
    if (!is_valid_native_socket(fd)) {
        return;
    }
    close_native_socket(fd);
    fd = INVALID_NATIVE_SOCKET;
}

inline long process_id() {
#if defined(TINYRPC_IO_WINSOCK) && !defined(__CYGWIN__)
    return static_cast<long>(::_getpid());
#else
    return static_cast<long>(::getpid());
#endif
}

}  // namespace tinyrpc::test

#endif  // TINYRPC_TESTS_TEST_SOCKET_COMPAT_HPP