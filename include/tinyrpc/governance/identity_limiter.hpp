#ifndef TINYRPC_GOVERNANCE_IDENTITY_LIMITER_HPP
#define TINYRPC_GOVERNANCE_IDENTITY_LIMITER_HPP

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/governance/rate_limiter.hpp"
#include "tinyrpc/metrics/registry.hpp"

namespace tinyrpc::governance {

struct IdentityLimitOptions {
    // One bucket per caller identity. Generous by default: this sheds a tenant that is
    // using the deployment as its own cluster, not a per-call quota.
    double rate_per_second = IDENTITY_LIMIT_RATE_PER_SECOND;
    double burst = IDENTITY_LIMIT_BURST;
    // Bounded because the key is chosen by the caller: the auth link resolves an identity
    // from a credential the peer supplied, so an unbounded map keyed by it is the leak
    // this limiter is supposed to prevent.
    std::size_t max_keys = IDENTITY_LIMIT_MAX_KEYS;
};

// Admission per caller identity, checked after auth resolved who is calling.
//
// Separate from PeerRateLimiter because the two answer different questions: the peer bucket
// asks "how much is this network sending", this one asks "how much of the service has this
// tenant taken". A deployment behind one load balancer has a single peer key and still needs
// to stop one tenant from crowding out the rest.
//
// The identity is not a secret and not validated here: it is whatever the auth link wrote.
// An empty identity is refused by the caller of allow_identity(), not turned into a bucket
// of its own -- "unknown" must not become one shared allowance.
class IdentityRateLimiter {
public:
    explicit IdentityRateLimiter(IdentityLimitOptions options = IdentityLimitOptions{})
        : options_(normalize(options)) {}

    IdentityRateLimiter(const IdentityRateLimiter&) = delete;
    IdentityRateLimiter& operator=(const IdentityRateLimiter&) = delete;

    // True when the identity may start one more call. `fallback` is used when `identity`
    // is empty, which is how a deployment without auth keeps the per peer shed in place
    // instead of granting everyone an unlimited identity.
    bool allow_identity(std::string_view identity, std::string_view fallback,
                        std::uint64_t now_ms) {
        const std::string key = !identity.empty() ? std::string(identity) : std::string(fallback);
        if (key.empty()) {
            return true;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        auto iterator = buckets_.find(key);
        if (iterator == buckets_.end()) {
            if (buckets_.size() >= options_.max_keys) {
                evict_lru_locked();
            }
            iterator = buckets_.try_emplace(key, options_.rate_per_second, options_.burst).first;
        }
        iterator->second.last_used_ms = now_ms;
        if (!iterator->second.limiter.try_acquire(now_ms)) {
            ++rejected_;
            return false;
        }
        return true;
    }

    std::size_t tracked_identities() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return buckets_.size();
    }

    std::uint64_t rejected_identities() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return rejected_;
    }

    // Live knobs for the admin plane. A running bucket keeps its tokens; only the refill
    // rate and the ceiling move, so raising the quota does not hand every identity a fresh
    // burst at the same instant.
    void set_rate_per_second(double rate) {
        if (!(rate > 0.0)) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        options_.rate_per_second = rate;
        for (auto& entry : buckets_) {
            entry.second.limiter.set_rate_per_second(rate);
        }
    }

    void set_burst_capacity(double burst) {
        if (!(burst >= 1.0)) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        options_.burst = burst;
        for (auto& entry : buckets_) {
            entry.second.limiter.set_burst_capacity(burst);
        }
    }

    // Lowering the ceiling evicts the least recently used buckets down to the new size:
    // the alternative is a table that only shrinks when the next identity arrives.
    void set_max_keys(std::size_t max_keys) {
        if (max_keys == 0) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        options_.max_keys = max_keys;
        while (buckets_.size() > options_.max_keys) {
            evict_lru_locked();
        }
    }

    const IdentityLimitOptions& options() const noexcept { return options_; }

    // Publishes the shed total. The counter lives as an absolute number here and the
    // registry only takes deltas, so the last published value is kept: two scrapes in a
    // row report the same total instead of doubling it. No labels: the identity is user
    // data and does not belong in a series name.
    void publish_metrics(metrics::Registry& registry) {
        std::uint64_t rejected = 0;
        std::uint64_t delta = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            rejected = rejected_;
            delta = rejected - published_rejected_;
            published_rejected_ = rejected;
        }
        if (delta == 0) {
            return;
        }
        (void)registry.add_counter("tinyrpc_rpc_identity_shed_total",
                                   "Calls refused by the per identity quota", delta);
    }

private:
    struct Bucket {
        Bucket(double rate, double burst) : limiter(rate, burst) {}
        TokenBucketRateLimiter limiter;
        std::uint64_t last_used_ms = 0;
    };

    static IdentityLimitOptions normalize(IdentityLimitOptions options) {
        if (options.max_keys == 0) {
            options.max_keys = 1;
        }
        return options;
    }

    void evict_lru_locked() {
        auto oldest = buckets_.begin();
        for (auto iterator = buckets_.begin(); iterator != buckets_.end(); ++iterator) {
            if (iterator->second.last_used_ms < oldest->second.last_used_ms) {
                oldest = iterator;
            }
        }
        if (oldest != buckets_.end()) {
            buckets_.erase(oldest);
        }
    }

    mutable std::mutex mutex_;
    IdentityLimitOptions options_;
    std::map<std::string, Bucket> buckets_;
    std::uint64_t rejected_ = 0;
    std::uint64_t published_rejected_ = 0;
};

}  // namespace tinyrpc::governance

#endif  // TINYRPC_GOVERNANCE_IDENTITY_LIMITER_HPP
