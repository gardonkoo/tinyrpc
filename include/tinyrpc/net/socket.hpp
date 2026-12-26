#ifndef TINYRPC_NET_SOCKET_HPP
#define TINYRPC_NET_SOCKET_HPP

#include "tinyrpc/net/internal/io_backend.hpp"

#if defined(TINYRPC_IO_WINSOCK)
#include "tinyrpc/net/internal/winsock_headers.hpp"
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#endif

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/internal/io_backend.hpp"
#include "tinyrpc/net/internal/socket_error.hpp"
#include "tinyrpc/net/internal/winsock.hpp"
#include "tinyrpc/net/socket_handle.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc {

inline int wait_socket_ready(NativeSocket fd, bool readable, bool writable,
                             int timeout_ms) noexcept;
inline bool socket_error_would_block(int error) noexcept;

#if defined(MSG_NOSIGNAL)
inline constexpr int SEND_NO_SIGNAL_FLAGS = MSG_NOSIGNAL;
#else
inline constexpr int SEND_NO_SIGNAL_FLAGS = 0;
#endif

// The length argument the socket calls take: an int under Winsock, socklen_t under
// POSIX. Spelling it once keeps the two ABIs from needing separate branches just to
// agree on an integer type, and keeps the choice out of every call site.
#if defined(TINYRPC_IO_WINSOCK)
using SocketLength = int;
#else
using SocketLength = socklen_t;
#endif

// Integer socket options, spelled once. Below this line the two ABIs differ in two ways that
// mean nothing to a caller: one takes const char* and the other const void*, and one reports the
// length back as an int while the other wants a socklen_t. An option whose value is not an int
// (a SOCKET, a timeval, a struct) is not squeezed through here on purpose: it keeps its own call,
// where the width it needs stays visible.
inline Expected<void> set_socket_option(NativeSocket fd, int level, int name, int value) {
    if (::setsockopt(fd, level, name, reinterpret_cast<const char*>(&value), sizeof(value)) != 0) {
        return ErrorCode::SOCKET_IO_ERROR;
    }
    return make_ok();
}

inline Expected<int> socket_option(NativeSocket fd, int level, int name) {
    int value = 0;
    SocketLength length = static_cast<SocketLength>(sizeof(value));
    if (::getsockopt(fd, level, name, reinterpret_cast<char*>(&value), &length) != 0) {
        return ErrorCode::SOCKET_IO_ERROR;
    }
    return value;
}

// Switches a socket to non-blocking mode; every reactor managed socket needs it.
inline Expected<void> set_nonblocking(NativeSocket fd) {
#if defined(TINYRPC_IO_WINSOCK)
    ::tinyrpc::net::internal::WinsockUlong mode = 1;
    if (::ioctlsocket(fd, ::tinyrpc::net::internal::WINSOCK_FIONBIO, &mode) ==
        ::tinyrpc::net::internal::NATIVE_SOCKET_ERROR) {
        return ErrorCode::SOCKET_IO_ERROR;
    }
    return make_ok();
#else
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return ErrorCode::SOCKET_IO_ERROR;
    }
    if (::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        return ErrorCode::SOCKET_IO_ERROR;
    }
    return make_ok();
#endif
}

// Prepares a socket the way every tinyrpc socket expects: non-blocking,
// close-on-exec and, on systems that need it, immune to SIGPIPE. Winsock
// sockets are non-inheritable when created by default and have no SIGPIPE.
inline Expected<void> prepare_socket(NativeSocket fd) {
#if defined(TINYRPC_IO_WINSOCK)
    return set_nonblocking(fd);
#else
    if (::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        return ErrorCode::SOCKET_IO_ERROR;
    }
    const Expected<void> non_blocking = set_nonblocking(fd);
    if (!non_blocking.has_value()) {
        return non_blocking.error();
    }
#if defined(SO_NOSIGPIPE)
    const Expected<void> no_sigpipe = set_socket_option(fd, SOL_SOCKET, SO_NOSIGPIPE, 1);
    if (!no_sigpipe.has_value()) {
        return no_sigpipe.error();
    }
#endif
    return make_ok();
#endif
}

// The value of IPV6_V6ONLY that means "this socket serves one family". The option's
// number is never written down here: it comes from the active header, which is the same
// one the platform's setsockopt() was built against (26 on Linux, 27 in w32api).
inline constexpr int SERVE_ONE_FAMILY = 1;

// Creates an unconnected TCP socket of `family` with the project's default flags. The
// family is a parameter instead of a constant so a caller that has already parsed an
// address asks for the family that address carries; nothing here decides addressing.
inline Expected<FdGuard> create_tcp_socket(int family) {
    if (family != AF_INET && family != AF_INET6) {
        return ErrorCode::INVALID_ARGUMENT;
    }
#if defined(TINYRPC_IO_WINSOCK)
    if (!::tinyrpc::net::internal::ensure_winsock().has_value()) {
        return ErrorCode::SOCKET_IO_ERROR;
    }
    const SOCKET fd = ::socket(family, SOCK_STREAM, IPPROTO_TCP);
    if (fd == INVALID_SOCKET) {
        return ErrorCode::SOCKET_IO_ERROR;
    }
#else
    const int fd = ::socket(family, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        return ErrorCode::SOCKET_IO_ERROR;
    }
#endif
    FdGuard guard(fd);
    const Expected<void> prepared = prepare_socket(fd);
    if (!prepared.has_value()) {
        return prepared.error();
    }
    return guard;
}

// The family a socket actually carries, asked of the kernel rather than remembered by
// the caller: a backend that has to pre-create the socket it will accept into (the IOCP
// one does) learns the listener's family here instead of assuming IPv4. Only a socket
// that is already bound or connected answers this: Winsock refuses getsockname() on an
// unbound socket with WSAEINVAL, so a caller that needs the family of a fresh socket has
// to record the one it asked for instead of reading it back.
inline Expected<int> socket_family(NativeSocket fd) {
    sockaddr_storage storage{};
    SocketLength length = static_cast<SocketLength>(sizeof(storage));
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&storage), &length) != 0) {
        return ErrorCode::SOCKET_IO_ERROR;
    }
    const int family = static_cast<int>(storage.ss_family);
    if (family != AF_INET && family != AF_INET6) {
        return ErrorCode::SOCKET_IO_ERROR;
    }
    return family;
}

// One address in either family, carrying the length bind() and connect() ask for. The
// family and the length travel with the bytes on purpose: parsing decides the family, and
// nothing above this seam has to hold a sockaddr_in or branch on AF_INET.
struct SocketAddress {
    sockaddr_storage storage{};
    SocketLength length = 0;

    // The address as the syscall layer spells it.
    const sockaddr* sockaddr_ptr() const noexcept {
        return reinterpret_cast<const sockaddr*>(&storage);
    }

    int family() const noexcept { return static_cast<int>(storage.ss_family); }

    // Whether these bytes are a v4 address. A caller picking a policy per family asks this
    // instead of comparing family() against AF_INET, so the constant stays on this side of
    // the seam and a policy file cannot grow a second opinion about what v4 means.
    bool is_ipv4() const noexcept { return storage.ss_family == AF_INET; }

    // The port the bytes carry, in host byte order. A family this seam does not carry
    // answers 0 instead of reading a union member of the wrong shape.
    std::uint16_t port() const noexcept {
        if (storage.ss_family == AF_INET) {
            return ntohs(reinterpret_cast<const sockaddr_in*>(&storage)->sin_port);
        }
        if (storage.ss_family == AF_INET6) {
            return ntohs(reinterpret_cast<const sockaddr_in6*>(&storage)->sin6_port);
        }
        return 0;
    }
};

// Strips the brackets a host with a port is written in: "[::1]" is the literal "::1". A
// bare host passes through untouched, so a caller that already split host and port needs
// no brackets, while an operator who writes "[::1]:8080" is not a parse error. A half
// bracketed or empty form stays INVALID_ARGUMENT rather than being guessed at.
inline Expected<std::string_view> unbracket_host(std::string_view host) {
    const bool opens = !host.empty() && host.front() == '[';
    const bool closes = !host.empty() && host.back() == ']';
    if (opens != closes) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    if (!opens) {
        if (host.empty()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        return host;
    }
    if (host.size() < 3) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    return host.substr(1, host.size() - 2);
}

// Parses a literal of either family; the port is host byte order. Zone ids ("fe80::1%eth0")
// stay INVALID_ARGUMENT: a scope id is a property of a link, so accepting the text without
// applying sin6_scope_id would silently dial the wrong interface.
inline Expected<SocketAddress> make_socket_address(std::string_view ip, std::uint16_t port) {
    const Expected<std::string_view> host = unbracket_host(ip);
    if (!host.has_value()) {
        return host.error();
    }
    if (host->find('%') != std::string_view::npos) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    const std::string text(*host);

    SocketAddress address{};
    sockaddr_in ipv4{};
    ipv4.sin_family = AF_INET;
    ipv4.sin_port = htons(port);
    if (::inet_pton(AF_INET, text.c_str(), &ipv4.sin_addr) == 1) {
        std::memcpy(&address.storage, &ipv4, sizeof(ipv4));
        address.length = static_cast<SocketLength>(sizeof(ipv4));
        return address;
    }
    sockaddr_in6 ipv6{};
    ipv6.sin6_family = AF_INET6;
    ipv6.sin6_port = htons(port);
    if (::inet_pton(AF_INET6, text.c_str(), &ipv6.sin6_addr) == 1) {
        std::memcpy(&address.storage, &ipv6, sizeof(ipv6));
        address.length = static_cast<SocketLength>(sizeof(ipv6));
        return address;
    }
    return ErrorCode::INVALID_ARGUMENT;
}

// The IPv4-only entry existing callers keep using. It answers with the same error code it
// always did and now runs the one parser in the tree, so v4 and v6 cannot drift apart.
inline Expected<sockaddr_in> make_ipv4_address(std::string_view ip, std::uint16_t port) {
    const Expected<SocketAddress> address = make_socket_address(ip, port);
    if (!address.has_value()) {
        return address.error();
    }
    if (address->family() != AF_INET) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    sockaddr_in parsed{};
    std::memcpy(&parsed, &address->storage, sizeof(parsed));
    return parsed;
}

// Whether a connect() would even be attempted for this literal. Both families parse, so a
// v6 literal is dialable; a name still is not, because resolving one belongs to the resolver
// above this layer.
inline bool can_dial(std::string_view ip, std::uint16_t port) {
    return make_socket_address(ip, port).has_value();
}

// The text form a request header needs for a host: an IPv6 literal goes in brackets, because a
// bare colon in Host or :authority reads as the port separator. Anything else, brackets included,
// is returned as it came.
inline std::string bracketed_host(std::string_view host) {
    if (host.find(':') == std::string_view::npos) {
        return std::string(host);
    }
    if (!host.empty() && host.front() == '[') {
        return std::string(host);
    }
    std::string bracketed;
    bracketed.reserve(host.size() + 2);
    bracketed += '[';
    bracketed.append(host.data(), host.size());
    bracketed += ']';
    return bracketed;
}

// Adopts an address the syscall layer produced -- getaddrinfo's ai_addr, the source a recvfrom
// fills in -- into the same struct parsing produces, so a caller never holds a sockaddr_in of
// its own. A family this seam does not carry, a null pointer, and a length the storage cannot
// hold all answer INVALID_ARGUMENT: truncating an address would be a wrong peer, not a short one.
inline Expected<SocketAddress> socket_address_from_native(const sockaddr* address,
                                                          SocketLength length) {
    if (address == nullptr || length == 0 ||
        static_cast<std::size_t>(length) > sizeof(sockaddr_storage)) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    if (address->sa_family != AF_INET && address->sa_family != AF_INET6) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    SocketAddress adopted{};
    std::memcpy(&adopted.storage, address, static_cast<std::size_t>(length));
    adopted.length = length;
    return adopted;
}

// The address as the family it really is. A v4 peer that arrived over a v6 socket is reported as
// ::ffff:a.b.c.d, and that is one peer with the v4 address it carries, not a v6 address of its own;
// anything else is returned unchanged. The twelve-byte prefix is compared directly rather than
// through IN6_IS_ADDR_V4MAPPED because the macro is spelled differently by the two ABIs' headers
// and this is the definition it stands for.
inline SocketAddress without_v4_mapping(SocketAddress address) {
    if (address.family() != AF_INET6) {
        return address;
    }
    const auto* mapped = reinterpret_cast<const sockaddr_in6*>(&address.storage);
    const std::uint8_t* bytes = mapped->sin6_addr.s6_addr;
    for (int index = 0; index < 10; ++index) {
        if (bytes[index] != 0) {
            return address;
        }
    }
    if (bytes[10] != 0xFF || bytes[11] != 0xFF) {
        return address;
    }
    sockaddr_in plain{};
    plain.sin_family = AF_INET;
    std::memcpy(&plain.sin_addr, bytes + 12, 4);
    SocketAddress unmapped{};
    std::memcpy(&unmapped.storage, &plain, sizeof(plain));
    unmapped.length = static_cast<SocketLength>(sizeof(plain));
    return unmapped;
}

// The address's network part at `prefix_bits`, written the way inet_ntop writes it: no port, no
// family scaffolding, and the canonical compressed form for v6. This is the block a limiter counts
// under, so it has to be derived from the bytes -- two spellings of one prefix ("::1" and
// "0:0:0:0:0:0:0:1") are the same block, and comparing the text would say they are not.
inline Expected<std::string> network_text(const SocketAddress& address, unsigned prefix_bits) {
    sockaddr_storage masked{};
    std::memcpy(&masked, &address.storage, sizeof(masked));
    char text[INET6_ADDRSTRLEN] = {0};
    if (address.family() == AF_INET) {
        if (prefix_bits > 32) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        auto* plain = reinterpret_cast<sockaddr_in*>(&masked);
        // Mask the network-order octets in place: sin_addr already holds the address in network
        // order, so the prefix is the leading bits of those four bytes and no host-order round trip
        // is needed. Calling ntohl/htonl here would also mean calling a macro on the BSDs, where
        // <netinet/in.h> defines them as macros -- and a "::ntohl(" spelled with the scope
        // qualifier does not survive that expansion.
        auto* octets = reinterpret_cast<unsigned char*>(&plain->sin_addr);
        for (unsigned bit = prefix_bits; bit < 32; ++bit) {
            octets[bit / 8] &= static_cast<unsigned char>(~(0x80u >> (bit % 8)));
        }
        if (::inet_ntop(AF_INET, &plain->sin_addr, text, sizeof(text)) == nullptr) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        return std::string(text);
    }
    if (address.family() == AF_INET6) {
        if (prefix_bits > 128) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        auto* wide = reinterpret_cast<sockaddr_in6*>(&masked);
        for (unsigned bit = prefix_bits; bit < 128; ++bit) {
            wide->sin6_addr.s6_addr[bit / 8] &= static_cast<unsigned char>(~(0x80u >> (bit % 8)));
        }
        if (::inet_ntop(AF_INET6, &wide->sin6_addr, text, sizeof(text)) == nullptr) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        return std::string(text);
    }
    return ErrorCode::INVALID_ARGUMENT;
}

// The address as text, unmasked: what inet_ntop writes for these bytes, with no port and no
// brackets. The resolver needs this because getaddrinfo answers in bytes and the endpoint it
// hands upward is text.
inline Expected<std::string> address_text(const SocketAddress& address) {
    return network_text(address, address.is_ipv4() ? 32u : 128u);
}

// The peer address of an accepted socket, as the kernel reports it: dotted for IPv4 and
// colon form for IPv6, with no port. It lives below the text helpers because it is one of
// their callers -- the kernel's answer is adopted into the seam and written back out the
// same way a parsed literal is.
inline std::string peer_text(NativeSocket fd) {
    sockaddr_storage storage{};
    SocketLength length = static_cast<SocketLength>(sizeof(storage));
    if (::getpeername(fd, reinterpret_cast<sockaddr*>(&storage), &length) != 0) {
        return std::string();
    }
    const Expected<SocketAddress> address =
        socket_address_from_native(reinterpret_cast<const sockaddr*>(&storage), length);
    if (!address.has_value()) {
        return std::string();
    }
    const Expected<std::string> text = address_text(*address);
    if (!text.has_value()) {
        return std::string();
    }
    return text.value();
}

// Binds a socket to an address from the seam, and makes that address reusable in the
// sense each platform means. POSIX wants SO_REUSEADDR so a restart after a crash is not
// a wait; Winsock's SO_REUSEADDR lets a second process steal an active port, so exclusive
// binding is used there instead and "address already in use" stays a real error.
inline Expected<void> bind_socket(NativeSocket fd, const SocketAddress& address) {
    if (address.length == 0) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    if (address.family() == AF_INET6) {
        // One family per listener, stated instead of inherited: Linux would otherwise answer
        // on 0.0.0.0 as well, and everything above this seam — the reported family, the peer
        // text, the port a server logs — is written for a socket that carries one family.
        // A dual-stack service opens one listener per family instead.
        const Expected<void> one_family =
            set_socket_option(fd, IPPROTO_IPV6, IPV6_V6ONLY, SERVE_ONE_FAMILY);
        if (!one_family.has_value()) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
    }
    const Expected<void> reusable =
#if defined(TINYRPC_IO_WINSOCK)
        set_socket_option(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#else
        set_socket_option(fd, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
    if (!reusable.has_value()) {
        return ErrorCode::SOCKET_IO_ERROR;
    }
    if (::bind(fd, address.sockaddr_ptr(), address.length) != 0) {
        return ErrorCode::SOCKET_IO_ERROR;
    }
    return make_ok();
}

// Marks a bound socket as accepting connections.
inline Expected<void> listen_socket(NativeSocket fd,
                                    std::uint32_t backlog = SERVER_LISTEN_BACKLOG) {
    if (::listen(fd, static_cast<int>(backlog)) != 0) {
        return ErrorCode::SOCKET_IO_ERROR;
    }
    return make_ok();
}

// Creates a listening socket bound to ip:port. Port 0 asks the kernel for a free port;
// read it back with bound_port(). The address decides the family, and one listener carries
// one family: a dual-stack service opens one listener per family instead of relying on a
// wildcard socket, which is why bind_socket() makes a v6 listener v6-only.
inline Expected<FdGuard> create_tcp_listener(std::string_view ip, std::uint16_t port,
                                             std::uint32_t backlog = SERVER_LISTEN_BACKLOG) {
    const auto address = make_socket_address(ip, port);
    if (!address.has_value()) {
        return address.error();
    }

    auto socket = create_tcp_socket(address->family());
    if (!socket.has_value()) {
        return socket.error();
    }
    FdGuard guard = std::move(*socket);
    const NativeSocket fd = guard.get();

    const Expected<void> bound = bind_socket(fd, *address);
    if (!bound.has_value()) {
        return bound.error();
    }
    const Expected<void> listening = listen_socket(fd, backlog);
    if (!listening.has_value()) {
        return listening.error();
    }
    return guard;
}

// Accepts one pending connection as a non-blocking socket.
inline Expected<FdGuard> accept_socket(NativeSocket listener_fd) {
    // One test covers both ABIs: accept() reports -1 on POSIX and INVALID_SOCKET on Winsock,
    // and INVALID_NATIVE_SOCKET is exactly that value per platform.
    const NativeSocket fd = ::accept(listener_fd, nullptr, nullptr);
    if (fd == INVALID_NATIVE_SOCKET) {
        return ErrorCode::SOCKET_IO_ERROR;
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
inline Expected<FdGuard> accept_connection(NativeSocket listener_fd) {
    auto guard = accept_socket(listener_fd);
    if (!guard.has_value()) {
        return guard.error();
    }
    // RPC traffic is small and latency bound, so Nagle has nothing to batch.
    (void)set_socket_option(guard->get(), IPPROTO_TCP, TCP_NODELAY, 1);
    return guard;
}

// How a dial ended, and the socket error that ended it. The reason travels out of the transport
// because the callers above it map a failed dial into their own vocabularies: an HTTP client
// separates refused from unreachable from timed out, while an RPC channel only needs to know the
// peer could not be reached at all.
struct DialResult {
    enum class Status { CONNECTED, TIMED_OUT, FAILED };
    Status status = Status::FAILED;
    // The socket error behind a FAILED dial; 0 when no socket call reported one.
    int error = 0;
};

// The one connect sequence in the tree: start the handshake, wait for it to settle, and read back
// what the kernel decided. The socket stays non-blocking either way, so a connected dial means
// established, not that later calls will block. `address` comes from make_socket_address().
inline DialResult dial_socket(NativeSocket fd, const SocketAddress& address,
                              std::uint32_t timeout_ms) {
    DialResult result;
    if (::connect(fd, address.sockaddr_ptr(), address.length) == 0) {
        result.status = DialResult::Status::CONNECTED;
        return result;
    }
    result.error = ::tinyrpc::net::internal::last_socket_error();
    if (!socket_error_would_block(result.error)) {
        return result;
    }
    // WSAPoll does not report a failed non-blocking connect, which is why
    // wait_socket_ready() waits through select() there; the SO_ERROR read below is what
    // turns "writable" into "connected".
    const int ready = wait_socket_ready(fd, false, true, static_cast<int>(timeout_ms));
    if (ready == 0) {
        result.status = DialResult::Status::TIMED_OUT;
        return result;
    }
    if (ready < 0) {
        // The wait itself failed; the error it left is the one worth reporting, not the
        // EINPROGRESS that sent us here.
        result.error = ::tinyrpc::net::internal::last_socket_error();
        return result;
    }
    const Expected<int> pending_error = socket_option(fd, SOL_SOCKET, SO_ERROR);
    if (!pending_error.has_value()) {
        return result;
    }
    if (pending_error.value() != 0) {
        result.error = pending_error.value();
        return result;
    }
    result.status = DialResult::Status::CONNECTED;
    result.error = 0;
    return result;
}

// Starts a connection to an address from the seam and waits up to timeout_ms for the
// handshake to finish, reporting success or failure in this layer's own vocabulary. A caller
// that can tell refused from unreachable from timed out apart calls dial_socket() instead.
inline Expected<void> connect_socket(NativeSocket fd, const SocketAddress& address,
                                     std::uint32_t timeout_ms = CLIENT_DEFAULT_CONNECT_TIMEOUT_MS) {
    if (address.length == 0) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    if (dial_socket(fd, address, timeout_ms).status != DialResult::Status::CONNECTED) {
        return ErrorCode::SOCKET_IO_ERROR;
    }
    return make_ok();
}

// Connects to ip:port with a bounded wait, then leaves the socket non-blocking and tuned for
// request/response traffic. The literal names the family, so the socket is created for the one it
// asks for and nothing here prefers either family over the other.
inline Expected<FdGuard> connect_tcp(std::string_view ip, std::uint16_t port,
                                     std::uint32_t timeout_ms = CLIENT_DEFAULT_CONNECT_TIMEOUT_MS) {
    const auto address = make_socket_address(ip, port);
    if (!address.has_value()) {
        return address.error();
    }
    auto socket = create_tcp_socket(address->family());
    if (!socket.has_value()) {
        return socket.error();
    }
    FdGuard guard = std::move(*socket);
    const NativeSocket fd = guard.get();

    const Expected<void> connected = connect_socket(fd, *address, timeout_ms);
    if (!connected.has_value()) {
        return connected.error();
    }
    // Request/response traffic is small and latency bound; Nagle would hold a
    // request back until the previous one is acknowledged.
    (void)set_socket_option(fd, IPPROTO_TCP, TCP_NODELAY, 1);
    return guard;
}

// Reads back the local address of a bound socket. A port 0 request comes back as the
// port the kernel chose, and the family travels with the bytes, so nothing above this
// has to know which family it asked for.
inline Expected<SocketAddress> bound_address(NativeSocket fd) {
    SocketAddress address{};
    address.length = static_cast<SocketLength>(sizeof(address.storage));
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&address.storage), &address.length) != 0) {
        return ErrorCode::SOCKET_IO_ERROR;
    }
    return address;
}

// Reads back the local port of a bound socket, useful when binding port 0.
inline Expected<std::uint16_t> bound_port(NativeSocket fd) {
    const Expected<SocketAddress> address = bound_address(fd);
    if (!address.has_value()) {
        return address.error();
    }
    return address->port();
}

// Platform-neutral classification of the last socket error.
inline bool socket_error_would_block(int error) noexcept {
#if defined(TINYRPC_IO_WINSOCK)
    return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS;
#else
    return error == EAGAIN || error == EWOULDBLOCK || error == EINPROGRESS;
#endif
}

inline bool socket_error_interrupted(int error) noexcept {
#if defined(TINYRPC_IO_WINSOCK)
    return error == WSAEINTR;
#else
    return error == EINTR;
#endif
}

inline bool socket_error_reset(int error) noexcept {
#if defined(TINYRPC_IO_WINSOCK)
    return error == WSAECONNRESET || error == WSAECONNABORTED || error == WSAENOTCONN;
#else
    return error == ECONNRESET || error == ECONNABORTED || error == EPIPE;
#endif
}

// Waits for readability and/or writability. Returns > 0 ready, 0 timeout, < 0 error;
// EINTR is retried internally so callers only distinguish deadline from failure.
inline int wait_socket_ready(NativeSocket fd, bool readable, bool writable,
                             int timeout_ms) noexcept {
#if defined(TINYRPC_IO_WINSOCK)
    // WSAPoll does not reliably report a failed non-blocking connect; select()
    // reports it through exceptfds and works for ordinary readiness too.
    const int bounded = timeout_ms < 0 ? 0 : timeout_ms;
    for (;;) {
        fd_set read_set;
        fd_set write_set;
        fd_set except_set;
        FD_ZERO(&read_set);
        FD_ZERO(&write_set);
        FD_ZERO(&except_set);
        if (readable) {
            FD_SET(fd, &read_set);
        }
        if (writable) {
            FD_SET(fd, &write_set);
            FD_SET(fd, &except_set);
        }
        TIMEVAL wait{};
        wait.tv_sec = static_cast<decltype(wait.tv_sec)>(bounded / 1000);
        wait.tv_usec = static_cast<decltype(wait.tv_usec)>((bounded % 1000) * 1000);
        const int ready =
            ::select(0, readable ? &read_set : nullptr, writable ? &write_set : nullptr,
                     writable ? &except_set : nullptr, &wait);
        if (ready < 0 && ::tinyrpc::net::internal::last_socket_error() == WSAEINTR) {
            continue;
        }
        return ready;
    }
#else
    pollfd pending{};
    pending.fd = fd;
    pending.events = 0;
    if (readable) {
        pending.events = static_cast<short>(pending.events | POLLIN);
    }
    if (writable) {
        pending.events = static_cast<short>(pending.events | POLLOUT);
    }
    int ready = 0;
    do {
        ready = ::poll(&pending, 1, timeout_ms);
    } while (ready < 0 && errno == EINTR);
    return ready;
#endif
}

inline std::ptrdiff_t recv_socket(NativeSocket fd, std::uint8_t* destination,
                                  std::size_t capacity) {
#if defined(TINYRPC_IO_WINSOCK)
    const int received =
        ::recv(fd, reinterpret_cast<char*>(destination), static_cast<int>(capacity), 0);
    return static_cast<std::ptrdiff_t>(received);
#else
    return ::recv(fd, destination, capacity, 0);
#endif
}

// What is waiting on a socket, without taking it. Zero is the answer a client needs before it
// lends a parked connection: a readable socket that yields no byte is end of file, so the peer
// closed while the socket sat idle -- and a call written into that socket fails on its reply,
// after a round trip it never needed to spend. A negative return is "nothing to read" or an
// error, and neither proves the peer gone.
inline std::ptrdiff_t peek_socket(NativeSocket fd, std::uint8_t* destination,
                                  std::size_t capacity) {
#if defined(TINYRPC_IO_WINSOCK)
    const int peeked =
        ::recv(fd, reinterpret_cast<char*>(destination), static_cast<int>(capacity), MSG_PEEK);
    return static_cast<std::ptrdiff_t>(peeked);
#else
    return ::recv(fd, destination, capacity, MSG_PEEK);
#endif
}

inline std::ptrdiff_t send_socket(NativeSocket fd, const std::uint8_t* source, std::size_t size) {
#if defined(TINYRPC_IO_WINSOCK)
    const int sent = ::send(fd, reinterpret_cast<const char*>(source), static_cast<int>(size),
                            SEND_NO_SIGNAL_FLAGS);
    return static_cast<std::ptrdiff_t>(sent);
#else
    return ::send(fd, source, size, SEND_NO_SIGNAL_FLAGS);
#endif
}

// A frame is a couple of parts; the batch limit exists only so a queue a caller built from
// many parts still goes out in order. 64 sits far below IOV_MAX (1024 on Linux), and an
// order-preserving split costs a batch boundary rather than a copy.
inline constexpr std::size_t MAX_SCATTER_PARTS = 64;

// Hands several buffers to the socket in the order given, one gather call per batch, and
// reports the total it accepted. Same contract as send_socket(): a short write stops the
// batch and what the socket did not take stays with the caller.
//
// This is the seam's business rather than the transport's because the two ABIs gather with
// different types (iovec versus WSABUF) and different calls (sendmsg versus WSASend). One
// caller above this line asks for a scatter write without knowing which it gets.
inline std::ptrdiff_t send_scatter_socket(NativeSocket fd, const BufferView* parts,
                                          std::size_t count) {
#if defined(TINYRPC_IO_WINSOCK)
    // WSASend takes the whole batch with the same short-write contract as sendmsg: a
    // reply's prefix and body leave in one overlapped-capable call.
    std::ptrdiff_t total = 0;
    std::size_t next = 0;
    while (next < count) {
        std::array<WSABUF, MAX_SCATTER_PARTS> buffers{};
        std::size_t used = 0;
        std::size_t batched = 0;
        while (next < count && used < buffers.size()) {
            const BufferView part = parts[next++];
            if (part.empty()) {
                continue;
            }
            buffers[used].buf = const_cast<char*>(reinterpret_cast<const char*>(part.data()));
            buffers[used].len = static_cast<ULONG>(part.size());
            batched += part.size();
            ++used;
        }
        if (used == 0) {
            break;
        }
        DWORD sent = 0;
        if (::WSASend(fd, buffers.data(), static_cast<DWORD>(used), &sent, 0, nullptr, nullptr) ==
            SOCKET_ERROR) {
            return total == 0 ? -1 : total;
        }
        total += static_cast<std::ptrdiff_t>(sent);
        if (static_cast<std::size_t>(sent) < batched) {
            break;
        }
    }
    return total;
#else
    // One sendmsg for the whole frame: the prefix and the body leave in a single syscall,
    // and MSG_NOSIGNAL keeps a peer that went away from raising SIGPIPE, exactly as the
    // single buffer path does.
    std::ptrdiff_t total = 0;
    std::size_t next = 0;
    while (next < count) {
        std::array<iovec, MAX_SCATTER_PARTS> iovecs{};
        std::size_t used = 0;
        std::size_t batched = 0;
        while (next < count && used < iovecs.size()) {
            const BufferView part = parts[next++];
            if (part.empty()) {
                continue;
            }
            // sendmsg only reads through iov_base, but POSIX declares the field mutable.
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
            iovecs[used].iov_base = const_cast<std::uint8_t*>(part.data());
            iovecs[used].iov_len = part.size();
            batched += part.size();
            ++used;
        }
        if (used == 0) {
            break;
        }
        msghdr message{};
        message.msg_iov = iovecs.data();
        message.msg_iovlen = used;
        const std::ptrdiff_t sent = ::sendmsg(fd, &message, SEND_NO_SIGNAL_FLAGS);
        if (sent < 0) {
            return total == 0 ? sent : total;
        }
        total += sent;
        if (static_cast<std::size_t>(sent) < batched) {
            // The socket filled on this batch: what it did not take stays with the caller.
            break;
        }
    }
    return total;
#endif
}

// Sends the FIN while the handle is still ours. Closing a Winsock socket with an outstanding
// overlapped receive can turn the peer's EOF into a reset; POSIX close() already sends it, so
// the call is a no-op there. The transport asks for a graceful close, not for the mechanism.
inline void send_fin_before_close(NativeSocket fd) noexcept {
#if defined(TINYRPC_IO_WINSOCK)
    if (fd != INVALID_NATIVE_SOCKET) {
        (void)::shutdown(fd, SD_SEND);
    }
#else
    (void)fd;
#endif
}

// Drains a socket until it would block, the buffer is full or the peer closed.
inline Expected<std::size_t> read_available(NativeSocket fd, std::uint8_t* buffer,
                                            std::size_t capacity, bool& peer_closed) {
    peer_closed = false;
    if (capacity == 0) {
        return std::size_t{0};
    }
    std::size_t total = 0;
    for (;;) {
#if defined(TINYRPC_IO_WINSOCK)
        const int received = ::recv(fd, reinterpret_cast<char*>(buffer + total),
                                    static_cast<int>(capacity - total), 0);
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
        const int error = ::tinyrpc::net::internal::last_socket_error();
        if (error == WSAEINTR) {
            continue;
        }
        if (error == WSAEWOULDBLOCK || error == WSAEINPROGRESS) {
            return total;
        }
        return ErrorCode::SOCKET_IO_ERROR;
#else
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
        return ErrorCode::SOCKET_IO_ERROR;
#endif
    }
}

}  // namespace tinyrpc

#endif  // TINYRPC_NET_SOCKET_HPP