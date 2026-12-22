#ifndef TINYRPC_HTTP_INTERNAL_AUTH_THROTTLE_HPP
#define TINYRPC_HTTP_INTERNAL_AUTH_THROTTLE_HPP

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/governance/rate_limiter.hpp"

namespace tinyrpc::http::internal {

// The budget a caller spends by presenting credentials that do not match, in two dimensions.
//
// One bucket per source address answers "how fast may this caller guess at all", and one bucket
// for the plane answers "how fast may the plane be wrong in total". The first is what stops a
// single caller walking a word list; the second is what stops a spray that keeps changing which
// source or which secret it uses.
//
// The dimension that is deliberately absent is the presented secret. A bucket per secret would
// hand one source a fresh budget for every new guess, which is the opposite of what a throttle is
// for: the more it guesses, the longer it would be allowed to keep guessing. Keying on the source
// cannot be gamed that way, and it also keeps the map free of anything derived from a secret --
// the map holds addresses, and what a caller presented never reaches it.
//
// A correct credential is never refused here, because the admin plane only charges this after a
// comparison has already failed. That is what makes per-source accounting safe to deploy: a
// caller that shares an address with a guesser -- a reverse proxy, a NAT, a shared bastion -- can
// still authenticate while the guesser is being slowed down.
class AuthThrottle {
public:
    // `source` is the peer address as text, or empty when the request did not carry one. An
    // empty source is one shared bucket rather than one bucket per request: a plane that cannot
    // tell callers apart must throttle them together, never give each of them a fresh budget.
    //
    // Returns false when the attempt should be answered 429 rather than 401. Both buckets are
    // charged on the way either way, so a refused caller does not get a free probe.
    bool charge(std::string_view source, std::uint64_t now_ms) {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool plane_allows = plane_.try_acquire(now_ms);
        Bucket& bucket = bucket_for_locked(source, now_ms);
        const bool source_allows = bucket.limiter.try_acquire(now_ms);
        return plane_allows && source_allows;
    }

    // How many sources the table is keeping. Exposed because "the map is capped" is a claim a
    // test and a metric can both check.
    std::size_t tracked_sources() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return buckets_.size();
    }

private:
    struct Bucket {
        Bucket(double rate, double burst) : limiter(rate, burst) {}

        governance::TokenBucketRateLimiter limiter;
        std::uint64_t last_ms = 0;
    };

    Bucket& bucket_for_locked(std::string_view source, std::uint64_t now_ms) {
        const std::string key(source);
        const auto found = buckets_.find(key);
        if (found != buckets_.end()) {
            found->second.last_ms = now_ms;
            return found->second;
        }
        if (buckets_.size() >= ADMIN_AUTH_MAX_SOURCES) {
            evict_oldest_locked();
        }
        const auto inserted =
            buckets_.emplace(std::piecewise_construct, std::forward_as_tuple(key),
                             std::forward_as_tuple(ADMIN_AUTH_SOURCE_FAILURE_RATE_PER_SECOND,
                                                   ADMIN_AUTH_SOURCE_FAILURE_BURST));
        inserted.first->second.last_ms = now_ms;
        return inserted.first->second;
    }

    // Linear because it only runs when the map is full, and a walk of a thousand entries beats
    // keeping a second index in step with every charge. The eviction is approximate on purpose:
    // it drops whoever looks oldest, and under a spray of fresh sources the plane bucket is what
    // actually ends the spray, not this.
    void evict_oldest_locked() {
        auto oldest = buckets_.begin();
        for (auto entry = buckets_.begin(); entry != buckets_.end(); ++entry) {
            if (entry->second.last_ms < oldest->second.last_ms) {
                oldest = entry;
            }
        }
        buckets_.erase(oldest);
    }

    mutable std::mutex mutex_;
    std::map<std::string, Bucket> buckets_;
    governance::TokenBucketRateLimiter plane_{ADMIN_AUTH_GLOBAL_FAILURE_RATE_PER_SECOND,
                                              ADMIN_AUTH_GLOBAL_FAILURE_BURST};
};

}  // namespace tinyrpc::http::internal

#endif  // TINYRPC_HTTP_INTERNAL_AUTH_THROTTLE_HPP
