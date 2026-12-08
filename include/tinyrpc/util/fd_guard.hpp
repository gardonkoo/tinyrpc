#ifndef TINYRPC_UTIL_FD_GUARD_HPP
#define TINYRPC_UTIL_FD_GUARD_HPP

#include <unistd.h>

namespace tinyrpc {

// RAII owner for a POSIX file descriptor.
//
// The destructor closes the descriptor, so early returns and error paths can
// never leak a socket or file descriptor. Ownership can be transferred out with
// release() and taken back with reset().
class FdGuard {
public:
    FdGuard() noexcept = default;

    explicit FdGuard(int fd) noexcept : fd_(fd) {}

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

    int get() const noexcept { return fd_; }

    bool valid() const noexcept { return fd_ >= 0; }

    explicit operator bool() const noexcept { return valid(); }

    // Gives up ownership and returns the raw descriptor, or -1 when empty.
    int release() noexcept {
        const int fd = fd_;
        fd_ = -1;
        return fd;
    }

    // Closes the current descriptor, then owns fd (default: nothing).
    void reset(int fd = -1) noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = fd;
    }

private:
    int fd_ = -1;
};

using UniqueFd = FdGuard;

}  // namespace tinyrpc

#endif  // TINYRPC_UTIL_FD_GUARD_HPP
