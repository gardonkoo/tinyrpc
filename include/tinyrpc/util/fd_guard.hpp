#ifndef TINYRPC_UTIL_FD_GUARD_HPP
#define TINYRPC_UTIL_FD_GUARD_HPP

#include "tinyrpc/net/internal/io_backend.hpp"
#include "tinyrpc/net/socket_handle.hpp"

namespace tinyrpc {

// RAII owner for one native descriptor or socket.
//
// The handle is an int file descriptor on POSIX and a SOCKET on IOCP builds.
// The destructor releases it through the platform's close primitive, so early
// returns and error paths can never leak a socket or file descriptor.
// Ownership can be transferred out with release() and taken back with reset().
class FdGuard {
public:
    FdGuard() noexcept = default;

    explicit FdGuard(NativeSocket fd) noexcept : fd_(fd) {}

    ~FdGuard() { reset(); }

    FdGuard(const FdGuard&) = delete;
    FdGuard& operator=(const FdGuard&) = delete;

    FdGuard(FdGuard&& other) noexcept : fd_(other.release()) {}

    FdGuard& operator=(FdGuard&& other) noexcept {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }

    NativeSocket get() const noexcept { return fd_; }

    bool valid() const noexcept { return is_valid_native_socket(fd_); }

    explicit operator bool() const noexcept { return valid(); }

    // Gives up ownership and returns the raw handle, or INVALID_NATIVE_SOCKET
    // when empty.
    NativeSocket release() noexcept {
        const NativeSocket fd = fd_;
        fd_ = INVALID_NATIVE_SOCKET;
        return fd;
    }

    // Closes the current handle, then owns fd (default: nothing).
    void reset(NativeSocket fd = INVALID_NATIVE_SOCKET) noexcept {
        if (is_valid_native_socket(fd_) && fd_ != fd) {
            close_native_socket(fd_);
        }
        fd_ = fd;
    }

private:
    NativeSocket fd_ = INVALID_NATIVE_SOCKET;
};

using UniqueFd = FdGuard;

}  // namespace tinyrpc

#endif  // TINYRPC_UTIL_FD_GUARD_HPP