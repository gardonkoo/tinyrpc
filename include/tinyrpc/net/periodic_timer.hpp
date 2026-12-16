#ifndef TINYRPC_NET_PERIODIC_TIMER_HPP
#define TINYRPC_NET_PERIODIC_TIMER_HPP

#include <sys/timerfd.h>
#include <unistd.h>

#include <cstdint>
#include <functional>
#include <utility>

#include "tinyrpc/net/reactor.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc {

// A timer descriptor that fires once per interval; attach it to a reactor and
// handle_read() invokes the callback.
//
// One instance clocks a whole server's timing wheel, so every server shares this
// implementation instead of carrying its own copy of the timer setup.
class PeriodicTimer : public EventHandler {
public:
    PeriodicTimer(Reactor& reactor, std::uint32_t interval_ms, std::function<void()> on_tick)
        : reactor_(reactor), on_tick_(std::move(on_tick)) {
        fd_.reset(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC));
        if (!fd_.valid()) {
            return;
        }
        itimerspec spec{};
        spec.it_interval.tv_sec = interval_ms / 1000U;
        spec.it_interval.tv_nsec = static_cast<long>(interval_ms % 1000U) * 1000000L;
        spec.it_value = spec.it_interval;
        if (::timerfd_settime(fd_.get(), 0, &spec, nullptr) < 0) {
            fd_.reset();
        }
    }

    ~PeriodicTimer() override {
        if (fd_.valid()) {
            (void)reactor_.remove(fd_.get());
        }
    }

    PeriodicTimer(const PeriodicTimer&) = delete;
    PeriodicTimer& operator=(const PeriodicTimer&) = delete;

    bool valid() const noexcept { return fd_.valid(); }

    bool handle_read() override {
        std::uint64_t expirations = 0;
        const ssize_t ignored = ::read(fd_.get(), &expirations, sizeof(expirations));
        (void)ignored;
        if (on_tick_) {
            on_tick_();
        }
        return true;
    }

    bool handle_write() override { return true; }

    void handle_error() override { (void)reactor_.remove(fd_.get()); }

    int fd() const override { return fd_.get(); }

private:
    Reactor& reactor_;
    FdGuard fd_;
    std::function<void()> on_tick_;
};

}  // namespace tinyrpc

#endif  // TINYRPC_NET_PERIODIC_TIMER_HPP