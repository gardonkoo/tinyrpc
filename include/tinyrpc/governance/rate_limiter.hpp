#ifndef TINYRPC_GOVERNANCE_RATE_LIMITER_HPP
#define TINYRPC_GOVERNANCE_RATE_LIMITER_HPP

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>

namespace tinyrpc::governance {

// Token bucket limiter with a millisecond clock supplied by the caller.
//
// The bucket starts full, refills at rate_per_second and never exceeds
// burst_capacity, so a short burst is allowed and the long run rate is capped.
// The critical section is a few arithmetic operations; the governor path is not
// hot enough to justify a lock-free bucket with two racing timestamps.
class TokenBucketRateLimiter {
public:
    explicit TokenBucketRateLimiter(double rate_per_second = 1000.0, double burst_capacity = 2000.0)
        : rate_(rate_per_second < 0.0 ? 0.0 : rate_per_second),
          capacity_(burst_capacity < 1.0 ? 1.0 : burst_capacity),
          tokens_(capacity_.load(std::memory_order_relaxed)) {}

    TokenBucketRateLimiter(const TokenBucketRateLimiter&) = delete;
    TokenBucketRateLimiter& operator=(const TokenBucketRateLimiter&) = delete;

    // Consumes tokens from the bucket. Returns false when the caller should be
    // rejected (mapped to RESOURCE_EXHAUSTED by the RPC layer).
    bool try_acquire(std::uint64_t now_ms, double tokens = 1.0) {
        if (tokens <= 0.0) {
            return true;
        }
        std::lock_guard<std::mutex> guard(mutex_);
        refill_locked(now_ms);
        if (tokens_ + 1e-9 < tokens) {
            rejected_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        tokens_ -= tokens;
        return true;
    }

    // Current token count after refilling to now_ms.
    double available(std::uint64_t now_ms) {
        std::lock_guard<std::mutex> guard(mutex_);
        refill_locked(now_ms);
        return tokens_;
    }

    double rate_per_second() const noexcept { return rate_.load(std::memory_order_relaxed); }
    double burst_capacity() const noexcept { return capacity_.load(std::memory_order_relaxed); }

    // Adopted from the admin plane. The token count is kept rather than reset, so a change
    // of limit is a change of limit and not a fresh burst for everybody; the next refill
    // clamps to the new ceiling.
    void set_rate_per_second(double rate_per_second) noexcept {
        rate_.store(rate_per_second < 0.0 ? 0.0 : rate_per_second, std::memory_order_relaxed);
    }

    void set_burst_capacity(double burst_capacity) noexcept {
        capacity_.store(burst_capacity < 1.0 ? 1.0 : burst_capacity, std::memory_order_relaxed);
    }

    std::uint64_t rejected_count() const noexcept {
        return rejected_.load(std::memory_order_relaxed);
    }

private:
    void refill_locked(std::uint64_t now_ms) {
        if (!started_) {
            started_ = true;
            last_ms_ = now_ms;
            tokens_ = capacity_.load(std::memory_order_relaxed);
            return;
        }
        if (now_ms <= last_ms_) {
            return;
        }
        const double elapsed_ms = static_cast<double>(now_ms - last_ms_);
        last_ms_ = now_ms;
        tokens_ = std::min(capacity_.load(std::memory_order_relaxed),
                           tokens_ + elapsed_ms * rate_.load(std::memory_order_relaxed) / 1000.0);
    }

    std::atomic<double> rate_{0.0};
    std::atomic<double> capacity_{1.0};
    double tokens_ = 0.0;
    std::uint64_t last_ms_ = 0;
    bool started_ = false;
    mutable std::mutex mutex_;
    std::atomic<std::uint64_t> rejected_{0};
};

}  // namespace tinyrpc::governance

#endif  // TINYRPC_GOVERNANCE_RATE_LIMITER_HPP
