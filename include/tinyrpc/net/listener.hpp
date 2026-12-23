#ifndef TINYRPC_NET_LISTENER_HPP
#define TINYRPC_NET_LISTENER_HPP

#include <cstdint>
#include <string_view>
#include <utility>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc {

class Listener;

// Binds and listens on ip:port, and answers with the listener that came of it. Port 0 asks
// the kernel for a free port; Listener::port() reports the one it chose, so no caller has to
// keep the descriptor in one hand and the port it hoped for in the other.
inline Expected<Listener> listen_tcp(std::string_view ip, std::uint16_t port,
                                     std::uint32_t backlog = SERVER_LISTEN_BACKLOG);

// A listening socket together with the address it ended up on.
class Listener {
public:
    Listener(Listener&& other) noexcept = default;
    Listener& operator=(Listener&& other) noexcept = default;

    Listener(const Listener&) = delete;
    Listener& operator=(const Listener&) = delete;

    ~Listener() = default;

    NativeSocket fd() const noexcept { return fd_.get(); }

    explicit operator bool() const noexcept { return fd_.valid(); }

    // The family the bound address carries. A caller that has to pre-create an accept socket
    // asks here instead of assuming IPv4, and a dual-stack service holds one listener per
    // family rather than one wildcard socket.
    int family() const noexcept { return address_.family(); }

    // The bound port, host byte order: a port 0 request has already been resolved by the
    // kernel.
    std::uint16_t port() const noexcept { return address_.port(); }

    const SocketAddress& address() const noexcept { return address_; }

    // Accepts one pending connection. Non-blocking, like the listener itself.
    Expected<FdGuard> accept() const { return accept_socket(fd_.get()); }

    // Hands the descriptor to whoever will run the accept loop. Ownership moves, so the caller
    // closes it from here on; the address stays readable, so a server can still report the
    // port it is about to serve on.
    FdGuard release() && { return std::move(fd_); }

private:
    friend Expected<Listener> listen_tcp(std::string_view ip, std::uint16_t port,
                                         std::uint32_t backlog);

    Listener(FdGuard fd, SocketAddress address) : fd_(std::move(fd)), address_(address) {}

    FdGuard fd_;
    SocketAddress address_;
};

inline Expected<Listener> listen_tcp(std::string_view ip, std::uint16_t port,
                                     std::uint32_t backlog) {
    auto listener = create_tcp_listener(ip, port, backlog);
    if (!listener.has_value()) {
        return listener.error();
    }
    FdGuard guard = std::move(*listener);
    const Expected<SocketAddress> address = bound_address(guard.get());
    if (!address.has_value()) {
        return address.error();
    }
    return Listener(std::move(guard), address.value());
}

}  // namespace tinyrpc

#endif  // TINYRPC_NET_LISTENER_HPP
