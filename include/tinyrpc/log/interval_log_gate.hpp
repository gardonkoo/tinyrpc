#ifndef TINYRPC_LOG_INTERVAL_LOG_GATE_HPP
#define TINYRPC_LOG_INTERVAL_LOG_GATE_HPP

#include <chrono>
#include <cstdint>
#include <limits>
#include <string_view>

#include <atomic>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/log/logger.hpp"

namespace tinyrpc::log {

// Milliseconds that never run backwards, which is everything a window needs. A test can pass
// its own to move time without sleeping.
using WindowClock = std::uint64_t (*)() noexcept;

inline std::uint64_t steady_window_ms() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

// Lets one line of a repeating diagnostic through per window and keeps the rest as a count.
//
// The caller writes the line it was already writing when admit() says yes, and writes nothing
// when it says no; the events held back are reported as a count on the next window's first line
// and once more when the gate is destroyed. A subject that fires a million times a second
// therefore costs its first line, one rolled-up line per window and a tail, instead of a line
// per event -- the difference between a log and a flood.
//
// The window is part of the object's lifetime, which is why there is no start()/stop()/flush():
// constructing a gate opens a window, destroying it closes the last one and reports what it
// held. That is the whole contract, and it is what removes the way a hand-written close goes
// wrong -- an early return or a thrown exception cannot skip a destructor. Copying and moving
// are refused because two objects sharing one window would report the same events twice.
//
// One instance is safe to share across threads: the first event of a window is claimed by CAS
// and the losers only bump the count. It must not outlive logger(), which is the same rule
// every other writer of a log line follows.
class IntervalLogGate {
public:
    explicit IntervalLogGate(std::string_view subject,
                             std::uint32_t interval_ms = DIAGNOSTIC_LOG_INTERVAL_MS,
                             WindowClock clock = &steady_window_ms) noexcept
        : subject_(subject),
          interval_ms_(interval_ms == 0 ? DIAGNOSTIC_LOG_INTERVAL_MS : interval_ms),
          clock_(clock == nullptr ? &steady_window_ms : clock),
          window_opened_ms_(NO_WINDOW_MS) {}

    ~IntervalLogGate() noexcept { report(held_.exchange(0, std::memory_order_acq_rel)); }

    IntervalLogGate(const IntervalLogGate&) = delete;
    IntervalLogGate& operator=(const IntervalLogGate&) = delete;
    IntervalLogGate(IntervalLogGate&&) = delete;
    IntervalLogGate& operator=(IntervalLogGate&&) = delete;

    // True for the one event in this window that may write its own line.
    bool admit() noexcept {
        const std::uint64_t now = clock_();
        std::uint64_t opened = window_opened_ms_.load(std::memory_order_relaxed);
        if (opened != NO_WINDOW_MS && now - opened < interval_ms_) {
            held_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (!window_opened_ms_.compare_exchange_strong(opened, now, std::memory_order_acq_rel,
                                                       std::memory_order_relaxed)) {
            // Another thread opened this window between the load and the claim, so this event
            // belongs to it and only counts.
            held_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        // Claiming the window also closes the one before it: report what that one held back so
        // the count reaches the log without waiting for the object to die.
        report(held_.exchange(0, std::memory_order_acq_rel));
        return true;
    }

    // Events counted in the window that is open right now. A test needs it; the reporting path
    // does not.
    std::uint64_t held_back() const noexcept { return held_.load(std::memory_order_relaxed); }

private:
    static constexpr std::uint64_t NO_WINDOW_MS = (std::numeric_limits<std::uint64_t>::max)();

    void report(std::uint64_t held) noexcept {
        if (held == 0) {
            return;
        }
        AsyncLogger& sink = logger();
        if (!sink.enabled(Level::WARN)) {
            return;
        }
        sink.logf(Level::WARN, __FILE__, __LINE__,
                  "%.*s: %llu more in the last %u ms, rolled up instead of one line each",
                  static_cast<int>(subject_.size()), subject_.data(),
                  static_cast<unsigned long long>(held), interval_ms_);
    }

    std::string_view subject_;
    std::uint32_t interval_ms_;
    WindowClock clock_;
    std::atomic<std::uint64_t> window_opened_ms_;
    std::atomic<std::uint64_t> held_{0};
};

}  // namespace tinyrpc::log

#endif  // TINYRPC_LOG_INTERVAL_LOG_GATE_HPP
