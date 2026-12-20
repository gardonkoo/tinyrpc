#ifndef TINYRPC_NET_SOCKET_HANDLE_HPP
#define TINYRPC_NET_SOCKET_HANDLE_HPP

#include "tinyrpc/net/internal/io_backend.hpp"

#if defined(TINYRPC_IO_WINSOCK)
#include "tinyrpc/net/internal/winsock_headers.hpp"
#else
#include <unistd.h>
#endif

namespace tinyrpc {

#if defined(TINYRPC_IO_WINSOCK)
using NativeSocket = SOCKET;
inline constexpr NativeSocket INVALID_NATIVE_SOCKET = INVALID_SOCKET;

inline bool is_valid_native_socket(NativeSocket socket) noexcept {
    return socket != INVALID_SOCKET;
}

inline void close_native_socket(NativeSocket socket) noexcept {
    if (socket != INVALID_SOCKET) {
        (void)::closesocket(socket);
    }
}
#else
using NativeSocket = int;
inline constexpr NativeSocket INVALID_NATIVE_SOCKET = -1;

inline bool is_valid_native_socket(NativeSocket socket) noexcept {
    return socket >= 0;
}

inline void close_native_socket(NativeSocket socket) noexcept {
    if (socket >= 0) {
        (void)::close(socket);
    }
}
#endif

// Owns one OS socket handle and closes it exactly once. The handle type is an
// int descriptor on POSIX and a SOCKET on IOCP builds, so callers never branch
// on the platform to release a socket.
class SocketHandle {
public:
    SocketHandle() noexcept = default;
    explicit SocketHandle(NativeSocket handle) noexcept : handle_(handle) {}

    ~SocketHandle() { reset(); }

    SocketHandle(const SocketHandle&) = delete;
    SocketHandle& operator=(const SocketHandle&) = delete;

    SocketHandle(SocketHandle&& other) noexcept : handle_(other.release()) {}
    SocketHandle& operator=(SocketHandle&& other) noexcept {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }

    NativeSocket get() const noexcept { return handle_; }
    NativeSocket native_handle() const noexcept { return handle_; }
    bool valid() const noexcept { return is_valid_native_socket(handle_); }
    explicit operator bool() const noexcept { return valid(); }

    NativeSocket release() noexcept {
        const NativeSocket handle = handle_;
        handle_ = INVALID_NATIVE_SOCKET;
        return handle;
    }

    void reset(NativeSocket handle = INVALID_NATIVE_SOCKET) noexcept {
        if (handle_ != INVALID_NATIVE_SOCKET && handle_ != handle) {
            close_native_socket(handle_);
        }
        handle_ = handle;
    }

private:
    NativeSocket handle_ = INVALID_NATIVE_SOCKET;
};

using UniqueSocket = SocketHandle;

}  // namespace tinyrpc

#endif  // TINYRPC_NET_SOCKET_HANDLE_HPP