#ifndef TINYRPC_GOVERNANCE_CIRCUIT_BREAKER_HPP
#define TINYRPC_GOVERNANCE_CIRCUIT_BREAKER_HPP

#include <atomic>
#include <cstdint>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/log/logger.hpp"

namespace tinyrpc::governance {

// Three state breaker with a single half-open probe.
//
// Closed -> Open when the failure threshold is reached, Open -> HalfOpen after
// the open window elapses, and HalfOpen resolves to Closed on the probe's
// success or back to Open on its failure. allow() is safe to call from any IO
// or worker thread; the state machine uses compare-exchange transitions.
class CircuitBreaker {
public:
    enum class State { Closed, Open, HalfOpen };

    struct Options {
        std::uint32_t failure_threshold = 5;
        std::uint32_t open_duration_ms = CLIENT_ISOLATION_WINDOW_MS;
    };

    CircuitBreaker() : CircuitBreaker(Options{}) {}

    explicit CircuitBreaker(Options options)
        : failure_threshold_(normalize(options).failure_threshold),
          open_duration_ms_(normalize(options).open_duration_ms) {}

    CircuitBreaker(const CircuitBreaker&) = delete;
    CircuitBreaker& operator=(const CircuitBreaker&) = delete;

    // Returns false when the caller must fail fast.
    bool allow(std::uint64_t now_ms) {
        const int state = state_.load(std::memory_order_acquire);
        if (state == closed_state()) {
            return true;
        }
        if (state == open_state()) {
            if (now_ms < open_until_ms_.load(std::memory_order_acquire)) {
                rejected_.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            int expected = open_state();
            if (state_.compare_exchange_strong(expected, half_open_state(),
                                               std::memory_order_acq_rel)) {
                TINYRPC_LOG_INFO("circuit breaker half-open, sending a probe");
            }
            return acquire_probe();
        }
        return acquire_probe();
    }

    void on_success() {
        failures_.store(0, std::memory_order_relaxed);
        // Only a probe closes the breaker. A call admitted while it was closed can finish
        // after the breaker opened -- it was already inside the peer when the failures piled
        // up -- and such a late success is not the evidence the probe exists to bring back.
        // Closing on it skipped the half-open probe and put a peer that is still failing
        // back in front of the full traffic.
        if (!probe_in_flight_.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        const int previous = state_.exchange(closed_state(), std::memory_order_acq_rel);
        if (previous != closed_state()) {
            closed_transitions_.fetch_add(1, std::memory_order_relaxed);
            TINYRPC_LOG_INFO("circuit breaker closed after a successful probe");
        }
    }

    void on_failure(std::uint64_t now_ms) {
        probe_in_flight_.store(false, std::memory_order_release);
        const std::uint32_t failures = failures_.fetch_add(1, std::memory_order_relaxed) + 1;
        // Read once per failure rather than cached: this load is what makes a threshold
        // adopted from the admin plane visible to calls that were already running, and it
        // costs one relaxed load on a path that just took a lock or a syscall.
        if (state_.load(std::memory_order_acquire) == half_open_state() ||
            failures >= failure_threshold_.load(std::memory_order_relaxed)) {
            open(now_ms);
        }
    }

    State state() const noexcept {
        const int state = state_.load(std::memory_order_acquire);
        if (state == open_state()) {
            return State::Open;
        }
        return state == half_open_state() ? State::HalfOpen : State::Closed;
    }

    std::uint32_t consecutive_failures() const noexcept {
        return failures_.load(std::memory_order_relaxed);
    }

    std::uint32_t failure_threshold() const noexcept {
        return failure_threshold_.load(std::memory_order_relaxed);
    }

    std::uint32_t open_duration_ms() const noexcept {
        return open_duration_ms_.load(std::memory_order_relaxed);
    }

    // Adopted from the admin plane, so both are set while calls are running. A threshold
    // already passed by the current failure count does not open the breaker here: the
    // next failure judges by the new value, which keeps the state machine's transitions
    // in on_failure() where they can be reasoned about.
    void set_failure_threshold(std::uint32_t threshold) noexcept {
        failure_threshold_.store(threshold == 0 ? 1 : threshold, std::memory_order_relaxed);
    }

    // Applies to windows opened from now on. An open window already written to
    // open_until_ms_ was decided under the old value and is left alone.
    void set_open_duration_ms(std::uint32_t duration_ms) noexcept {
        open_duration_ms_.store(duration_ms, std::memory_order_relaxed);
    }

    std::uint64_t rejected_count() const noexcept {
        return rejected_.load(std::memory_order_relaxed);
    }

    std::uint64_t open_count() const noexcept {
        return opened_transitions_.load(std::memory_order_relaxed);
    }

    std::uint64_t close_count() const noexcept {
        return closed_transitions_.load(std::memory_order_relaxed);
    }

private:
    static constexpr int closed_state() noexcept { return 0; }
    static constexpr int open_state() noexcept { return 1; }
    static constexpr int half_open_state() noexcept { return 2; }

    static Options normalize(Options options) {
        if (options.failure_threshold == 0) {
            options.failure_threshold = 1;
        }
        return options;
    }

    bool acquire_probe() {
        if (!probe_in_flight_.exchange(true, std::memory_order_acq_rel)) {
            return true;
        }
        rejected_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    void open(std::uint64_t now_ms) {
        open_until_ms_.store(now_ms + open_duration_ms_.load(std::memory_order_relaxed),
                             std::memory_order_release);
        const int previous = state_.exchange(open_state(), std::memory_order_acq_rel);
        probe_in_flight_.store(false, std::memory_order_release);
        if (previous != open_state()) {
            opened_transitions_.fetch_add(1, std::memory_order_relaxed);
            TINYRPC_LOG_WARN("circuit breaker opened after %u failures",
                             failures_.load(std::memory_order_relaxed));
        }
    }

    std::atomic<std::uint32_t> failure_threshold_{5};
    std::atomic<std::uint32_t> open_duration_ms_{CLIENT_ISOLATION_WINDOW_MS};
    std::atomic<int> state_{closed_state()};
    std::atomic<bool> probe_in_flight_{false};
    std::atomic<std::uint32_t> failures_{0};
    std::atomic<std::uint64_t> open_until_ms_{0};
    std::atomic<std::uint64_t> rejected_{0};
    std::atomic<std::uint64_t> opened_transitions_{0};
    std::atomic<std::uint64_t> closed_transitions_{0};
};

}  // namespace tinyrpc::governance

#endif  // TINYRPC_GOVERNANCE_CIRCUIT_BREAKER_HPP
