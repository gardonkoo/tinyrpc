#ifndef TINYRPC_NET_WAKEUP_HPP
#define TINYRPC_NET_WAKEUP_HPP

#include <sys/eventfd.h>
#include <unistd.h>

#include <cstdint>

#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc {

// The cross-thread wake descriptor a reactor parks its wait on.
//
// One class owns the descriptor and the notify/drain pair, so a platform that
// has no eventfd supplies its own (a self-pipe, kqueue's EVFILT_USER) without
// touching a reactor loop. notify() is safe from any thread; drain() runs on
// the loop thread.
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
        fd_.reset(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
        return fd_.valid();
    }

    void reset() noexcept { fd_.reset(); }

    bool valid() const noexcept { return fd_.valid(); }

    int fd() const noexcept { return fd_.get(); }

    // Thread-safe: records one wakeup and makes the descriptor readable.
    void notify() noexcept {
        if (!fd_.valid()) {
            return;
        }
        const std::uint64_t one = 1;
        const ssize_t written = ::write(fd_.get(), &one, sizeof(one));
        (void)written;
    }

    // Clears pending wakeups; true when at least one had been notified.
    bool drain() noexcept {
        if (!fd_.valid()) {
            return false;
        }
        std::uint64_t total = 0;
        for (;;) {
            std::uint64_t value = 0;
            const ssize_t received = ::read(fd_.get(), &value, sizeof(value));
            if (received <= 0) {
                break;
            }
            total += value;
        }
        return total != 0;
    }

private:
    FdGuard fd_;
};

}  // namespace tinyrpc

#endif  // TINYRPC_NET_WAKEUP_HPP