#ifndef TINYRPC_NET_WAKEUP_HPP
#define TINYRPC_NET_WAKEUP_HPP

#include <unistd.h>

#include <cstdint>

#if defined(__linux__)
#include <sys/eventfd.h>
#else
#include <fcntl.h>
#endif

#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc::net::internal {

// The cross-thread wake descriptor a reactor parks its wait on.
//
// One class owns the descriptor and the notify/drain pair: Linux uses eventfd,
// while macOS and other POSIX systems use a non-blocking self-pipe. notify() is
// safe from any thread; drain() runs on the loop thread.
class Wakeup {
public:
    Wakeup() = default;

    ~Wakeup() = default;

    Wakeup(const Wakeup&) = delete;
    Wakeup& operator=(const Wakeup&) = delete;

    // Creates the descriptor; idempotent.
    bool open() {
        if (fd_.valid()) {
            return true;
        }
#if defined(__linux__)
        fd_.reset(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
        return fd_.valid();
#else
        int fds[2] = {-1, -1};
        if (::pipe(fds) != 0) {
            return false;
        }
        if (!configure_pipe_end(fds[0]) || !configure_pipe_end(fds[1])) {
            ::close(fds[0]);
            ::close(fds[1]);
            return false;
        }
        fd_.reset(fds[0]);
        write_fd_.reset(fds[1]);
        return true;
#endif
    }

    void reset() noexcept {
        write_fd_.reset();
        fd_.reset();
    }

    bool valid() const noexcept { return fd_.valid(); }

    int fd() const noexcept { return fd_.get(); }

    // Thread-safe: records one wakeup and makes the descriptor readable.
    void notify() noexcept {
        if (!fd_.valid()) {
            return;
        }
        const std::uint64_t one = 1;
        const int target = write_fd_.valid() ? write_fd_.get() : fd_.get();
        const ssize_t written = ::write(target, &one, sizeof(one));
        (void)written;
    }

    // Clears pending wakeups; true when at least one had been notified.
    bool drain() noexcept {
        if (!fd_.valid()) {
            return false;
        }
        std::uint64_t total = 0;
        char buffer[64];
        for (;;) {
            const ssize_t received = ::read(fd_.get(), buffer, sizeof(buffer));
            if (received <= 0) {
                break;
            }
            total += static_cast<std::uint64_t>(received);
        }
        return total != 0;
    }

private:
#if !defined(__linux__)
    static bool configure_pipe_end(int fd) {
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            return false;
        }
        return ::fcntl(fd, F_SETFD, FD_CLOEXEC) >= 0;
    }
#endif

    FdGuard fd_;
    FdGuard write_fd_;
};

}  // namespace tinyrpc::net::internal

#endif  // TINYRPC_NET_WAKEUP_HPP