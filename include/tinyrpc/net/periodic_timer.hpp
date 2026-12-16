#ifndef TINYRPC_NET_PERIODIC_TIMER_HPP
#define TINYRPC_NET_PERIODIC_TIMER_HPP

#include <cstdint>
#include <functional>
#include <utility>

#include "tinyrpc/net/reactor.hpp"

namespace tinyrpc {

// A periodic timer serviced by a reactor; handle_read() invokes the callback.
//
// One instance clocks a whole server's timing wheel, so every server shares this
// implementation instead of carrying its own copy of the timer setup. The
// reactor picks the platform timer: timerfd on Linux and EVFILT_TIMER on macOS.
class PeriodicTimer : public EventHandler {
public:
    PeriodicTimer(Reactor& reactor, std::uint32_t interval_ms, std::function<void()> on_tick)
        : reactor_(reactor), on_tick_(std::move(on_tick)) {
        valid_ = reactor_.add_timer(this, interval_ms).has_value();
    }

    ~PeriodicTimer() override { disarm(); }

    PeriodicTimer(const PeriodicTimer&) = delete;
    PeriodicTimer& operator=(const PeriodicTimer&) = delete;

    bool valid() const noexcept { return valid_; }

    bool handle_read() override {
        if (on_tick_) {
            on_tick_();
        }
        return true;
    }

    bool handle_write() override { return true; }

    void handle_error() override { disarm(); }

    int fd() const override { return -1; }

private:
    void disarm() noexcept {
        if (!valid_) {
            return;
        }
        valid_ = false;
        reactor_.remove_timer(this);
    }

    Reactor& reactor_;
    bool valid_ = false;
    std::function<void()> on_tick_;
};

}  // namespace tinyrpc

#endif  // TINYRPC_NET_PERIODIC_TIMER_HPP