#ifndef TINYRPC_NET_SOCKET_HPP
#define TINYRPC_NET_SOCKET_HPP

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc {

#if defined(MSG_NOSIGNAL)
inline constexpr int SEND_NO_SIGNAL_FLAGS = MSG_NOSIGNAL;
#else
inline constexpr int SEND_NO_SIGNAL_FLAGS = 0;
#endif

// Switches fd to non-blocking mode; every reactor managed socket needs it.
inline Expected<void> set_nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return ErrorCode::SOCKET_ERROR;
    }
    if (::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        return ErrorCode::SOCKET_ERROR;
    }
    return make_ok();
}

// Prepares a socket descriptor the way every tinyrpc socket expects: non-blocking,
// close-on-exec and, on systems that need it, immune to SIGPIPE. Spelled with
// fcntl() rather than SOCK_NONBLOCK/SOCK_CLOEXEC so POSIX targets without those
// Linux socket flags (macOS) can use the same path.
inline Expected<void> prepare_socket(int fd) {
    if (::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        return ErrorCode::SOCKET_ERROR;
    }
    const Expected<void> non_blocking = set_nonblocking(fd);
    if (!non_blocking.has_value()) {
        return non_blocking.error();
    }
#if defined(SO_NOSIGPIPE)
    int no_sigpipe = 1;
    if (::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe)) < 0) {
        return ErrorCode::SOCKET_ERROR;
    }
#endif
    return make_ok();
}

// Creates an unconnected IPv4 TCP socket with the project's default flags.
inline Expected<FdGuard> create_tcp_socket() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return ErrorCode::SOCKET_ERROR;
    }
    FdGuard guard(fd);
    const Expected<void> prepared = prepare_socket(fd);
    if (!prepared.has_value()) {
        return prepared.error();
    }
    return guard;
}

// Builds a sockaddr_in from a dotted IPv4 literal; the port is host byte order.
inline Expected<sockaddr_in> make_ipv4_address(std::string_view ip, std::uint16_t port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    const std::string text(ip);
    if (::inet_pton(AF_INET, text.c_str(), &address.sin_addr) != 1) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    return address;
}

// Whether a connect() would even be attempted for this literal. The answer comes from
// make_ipv4_address(), which is the parser every connect path uses, rather than from a
// second list of address families kept here: the day IPv6 reaches the transport, this
// predicate follows it without a second edit. A caller that has just resolved a name
// needs it because getaddrinfo() answers with both families whether or not the socket
// layer can use them, and a node nobody can dial is worse than no node -- it takes a
// turn in the load balancer and fails the call that lands on it.
inline bool can_dial(std::string_view ip, std::uint16_t port) {
    return make_ipv4_address(ip, port).has_value();
}

// The peer address of an accepted socket, as the kernel reports it: dotted for IPv4 and
// colon form for IPv6, with no port. The port is left out on purpose -- a caller that
// aggregates by /24 or /64 would have to strip it again, and one that keys by literal
// gets a key that survives the peer reconnecting.
//
// Empty when the kernel has no answer: a socket that was closed between accept and this
// call, a transport with no address peer, a unit test that never connected. Empty is a
// fact, not an error, and the limiter treats it as "nothing to key on".
inline std::string peer_text(int fd) {
    sockaddr_storage storage{};
    socklen_t length = static_cast<socklen_t>(sizeof(storage));
    if (::getpeername(fd, reinterpret_cast<sockaddr*>(&storage), &length) != 0) {
        return std::string();
    }
    char text[INET6_ADDRSTRLEN] = {0};
    if (storage.ss_family == AF_INET) {
        const auto* address = reinterpret_cast<const sockaddr_in*>(&storage);
        if (::inet_ntop(AF_INET, &address->sin_addr, text, sizeof(text)) == nullptr) {
            return std::string();
        }
        return std::string(text);
    }
    if (storage.ss_family == AF_INET6) {
        const auto* address = reinterpret_cast<const sockaddr_in6*>(&storage);
        if (::inet_ntop(AF_INET6, &address->sin6_addr, text, sizeof(text)) == nullptr) {
            return std::string();
        }
        return std::string(text);
    }
    return std::string();
}

// Creates a listening socket bound to ip:port. Port 0 asks the kernel for a
// free port; read it back with bound_port(). With `reuse_port` several
// listeners may bind the same port on the same host, which is how a reactor
// pool spreads accepts across threads.
inline Expected<FdGuard> create_tcp_listener(std::string_view ip, std::uint16_t port,
                                             std::uint32_t backlog = SERVER_LISTEN_BACKLOG,
                                             bool reuse_port = false) {
    const auto address = make_ipv4_address(ip, port);
    if (!address.has_value()) {
        return address.error();
    }

    auto socket = create_tcp_socket();
    if (!socket.has_value()) {
        return socket.error();
    }
    FdGuard guard = std::move(*socket);
    const int fd = guard.get();

    int reuse = 1;
    if (::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0) {
        return ErrorCode::SOCKET_ERROR;
    }
    if (reuse_port) {
        if (::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse)) < 0) {
            return ErrorCode::SOCKET_ERROR;
        }
    }
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&*address), sizeof(*address)) < 0) {
        return ErrorCode::SOCKET_ERROR;
    }
    if (::listen(fd, static_cast<int>(backlog)) < 0) {
        return ErrorCode::SOCKET_ERROR;
    }
    return guard;
}

// Accepts one pending connection as a non-blocking, close-on-exec descriptor.
// Spelled with accept() plus fcntl() rather than accept4(), so a second POSIX
// platform without accept4() only supplies this function instead of branching
// inside every caller.
inline Expected<FdGuard> accept_socket(int listener_fd) {
    const int fd = ::accept(listener_fd, nullptr, nullptr);
    if (fd < 0) {
        return ErrorCode::SOCKET_ERROR;
    }
    FdGuard guard(fd);
    const Expected<void> prepared = prepare_socket(fd);
    if (!prepared.has_value()) {
        return prepared.error();
    }
    return guard;
}

// Accepts one pending connection as a non-blocking descriptor tuned for RPC
// traffic.
inline Expected<FdGuard> accept_connection(int listener_fd) {
    auto guard = accept_socket(listener_fd);
    if (!guard.has_value()) {
        return guard.error();
    }
    int nodelay = 1;
    (void)::setsockopt(guard->get(), IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    return guard;
}

// Connects to ip:port with a bounded wait, then leaves the socket non-blocking.
inline Expected<FdGuard> connect_tcp(std::string_view ip, std::uint16_t port,
                                     std::uint32_t timeout_ms = CLIENT_DEFAULT_CONNECT_TIMEOUT_MS) {
    const auto address = make_ipv4_address(ip, port);
    if (!address.has_value()) {
        return address.error();
    }

    auto socket = create_tcp_socket();
    if (!socket.has_value()) {
        return socket.error();
    }
    FdGuard guard = std::move(*socket);
    const int fd = guard.get();

    if (::connect(fd, reinterpret_cast<const sockaddr*>(&*address), sizeof(*address)) == 0) {
        return guard;
    }
    if (errno != EINPROGRESS) {
        return ErrorCode::SOCKET_ERROR;
    }

    pollfd pending{};
    pending.fd = fd;
    pending.events = POLLOUT;
    int ready = 0;
    do {
        ready = ::poll(&pending, 1, static_cast<int>(timeout_ms));
    } while (ready < 0 && errno == EINTR);
    if (ready <= 0) {
        return ErrorCode::SOCKET_ERROR;
    }

    int error = 0;
    socklen_t length = sizeof(error);
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) < 0 || error != 0) {
        return ErrorCode::SOCKET_ERROR;
    }
    // Request/response traffic is small and latency bound; Nagle would hold a
    // request back until the previous one is acknowledged.
    int nodelay = 1;
    (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    return guard;
}

// Reads back the local port of a bound socket, useful when binding port 0.
inline Expected<std::uint16_t> bound_port(int fd) {
    sockaddr_in address{};
    socklen_t length = sizeof(address);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) < 0) {
        return ErrorCode::SOCKET_ERROR;
    }
    return ntohs(address.sin_port);
}

// Drains a socket until it would block, the buffer is full or the peer closed.
inline Expected<std::size_t> read_available(int fd, std::uint8_t* buffer, std::size_t capacity,
                                            bool& peer_closed) {
    peer_closed = false;
    if (capacity == 0) {
        return std::size_t{0};
    }
    std::size_t total = 0;
    for (;;) {
        const ssize_t received = ::recv(fd, buffer + total, capacity - total, 0);
        if (received > 0) {
            total += static_cast<std::size_t>(received);
            if (total == capacity) {
                return total;
            }
            continue;
        }
        if (received == 0) {
            peer_closed = true;
            return total;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return total;
        }
        return ErrorCode::SOCKET_ERROR;
    }
}

}  // namespace tinyrpc

#endif  // TINYRPC_NET_SOCKET_HPP
