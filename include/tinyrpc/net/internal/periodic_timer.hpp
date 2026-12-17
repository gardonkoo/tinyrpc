#ifndef TINYRPC_NET_PERIODIC_TIMER_HPP
#define TINYRPC_NET_PERIODIC_TIMER_HPP

#include <cstdint>
#include <functional>
#include <utility>

#include "tinyrpc/net/internal/reactor_io_driver.hpp"
#include "tinyrpc/net/io_driver.hpp"
#include "tinyrpc/net/reactor.hpp"

namespace tinyrpc::net::internal {

// A periodic timer serviced by an I/O driver; handle_read() invokes the callback.
//
// One instance clocks a whole server's timing wheel, so every server shares this
// implementation instead of carrying its own copy of the timer setup. The
// driver picks the platform timer: timerfd on Linux, EVFILT_TIMER on macOS and
// the loop's timer queue on IOCP.
class PeriodicTimer : public EventHandler {
public:
    PeriodicTimer(Reactor& reactor, std::uint32_t interval_ms, std::function<void()> on_tick)
        : driver_holder_(reactor), driver_(driver_holder_.get()), on_tick_(std::move(on_tick)) {
        valid_ = driver_.add_timer(this, interval_ms).has_value();
    }

    PeriodicTimer(IoDriver& driver, std::uint32_t interval_ms, std::function<void()> on_tick)
        : driver_holder_(driver), driver_(driver_holder_.get()), on_tick_(std::move(on_tick)) {
        valid_ = driver_.add_timer(this, interval_ms).has_value();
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

    NativeSocket fd() const override { return INVALID_NATIVE_SOCKET; }

private:
    void disarm() noexcept {
        if (!valid_) {
            return;
        }
        valid_ = false;
        driver_.remove_timer(this);
    }

    IoDriverHolder driver_holder_;
    IoDriver& driver_;
    bool valid_ = false;
    std::function<void()> on_tick_;
};

}  // namespace tinyrpc::net::internal

#endif  // TINYRPC_NET_PERIODIC_TIMER_HPP