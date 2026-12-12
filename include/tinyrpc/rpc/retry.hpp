#ifndef TINYRPC_RPC_RETRY_HPP
#define TINYRPC_RPC_RETRY_HPP

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <utility>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/util/buffer.hpp"

namespace tinyrpc::rpc {

// Attribute a caller sets to declare its call safe to repeat. The idempotency key in the
// metadata says the same thing for a mutating call and is what a server can dedup on; this
// flag is the case of a call that has no side effect at all and needs no key.
inline constexpr char kIdempotentAttribute[] = "call.idempotent";

// Attribute the retry link writes before each repeat, so an outer link or a log line can
// tell the first attempt from the third. 1 on the first attempt.
inline constexpr char kAttemptAttribute[] = "call.attempt";

struct RetryPolicy {
    // Total attempts, not retries: 3 means one call and at most two repeats.
    std::uint32_t max_attempts = 3;
    std::chrono::milliseconds initial_backoff{50};
    std::chrono::milliseconds max_backoff{500};
    // Growth factor of the backoff ceiling between attempts.
    std::uint32_t multiplier = 2;
};

// The errors a repeat can actually fix: the peer went away, its queue was full, or the
// transport closed under the frame. Deliberately not DEADLINE_EXCEEDED — the budget is
// already spent — and not anything that describes the request itself, because repeating a
// request the peer found unacceptable only spends the budget again.
inline constexpr bool is_retryable(ErrorCode error) noexcept {
    return error == ErrorCode::OVERLOADED || error == ErrorCode::CONNECTION_CLOSED ||
           error == ErrorCode::CONNECTION_TIMEOUT;
}

// Full jitter: a wait drawn from [0, ceiling]. Several clients that failed at the same
// instant otherwise retry in lockstep and rebuild the burst that failed them.
using BackoffSource = std::function<std::chrono::milliseconds(std::chrono::milliseconds)>;

using Sleeper = std::function<void(std::chrono::milliseconds)>;

// Injectable clock and sleep, so a test can assert the schedule instead of waiting it out.
struct RetryHooks {
    BackoffSource backoff;
    Sleeper sleep;
};

namespace detail {

// A per thread xorshift state. The point is decorrelation between clients that failed at
// the same instant, not unpredictability, so a full random source would be a heavier way
// of arriving at the same schedule.
inline std::uint32_t& retry_jitter_state() {
    thread_local std::uint32_t state = [] {
        const auto ticks =
            static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        return static_cast<std::uint32_t>(ticks ^ (ticks >> 32)) ^ 0x9E3779B9U;
    }();
    return state;
}

inline std::uint32_t next_jitter() {
    std::uint32_t& state = retry_jitter_state();
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

}  // namespace detail

inline RetryHooks default_retry_hooks() {
    RetryHooks hooks;
    hooks.backoff = [](std::chrono::milliseconds ceiling) {
        if (ceiling.count() <= 0) {
            return std::chrono::milliseconds(0);
        }
        const auto headroom = static_cast<std::uint32_t>(ceiling.count()) + 1U;
        return std::chrono::milliseconds(detail::next_jitter() % headroom);
    };
    hooks.sleep = [](std::chrono::milliseconds wait) {
        if (wait.count() > 0) {
            std::this_thread::sleep_for(wait);
        }
    };
    return hooks;
}

// Waits out a retryable failure and repeats the rest of the chain, which for a channel
// chain is the call itself. Only repeats a call that declared itself safe to repeat: an
// idempotency key in the metadata, or kIdempotentAttribute in the context.
//
// A retry link on a channel repeats on the same channel. Re-selecting a node needs the
// pool, so the client-level retry that reruns selection is a separate link with the same
// policy; this one is what makes a reset connection invisible to a single channel.
inline Interceptor make_retry_interceptor(RetryPolicy policy, RetryHooks hooks = {}) {
    if (!hooks.backoff || !hooks.sleep) {
        RetryHooks defaults = default_retry_hooks();
        if (!hooks.backoff) {
            hooks.backoff = std::move(defaults.backoff);
        }
        if (!hooks.sleep) {
            hooks.sleep = std::move(defaults.sleep);
        }
    }
    return [policy, hooks = std::move(hooks)](CallContext& context,
                                              const Next& next) -> Expected<Buffer> {
        const bool repeatable = context.metadata.idempotency_key.has_value() ||
                                context.attributes.count(kIdempotentAttribute) != 0;
        std::chrono::milliseconds ceiling = policy.initial_backoff;
        for (std::uint32_t attempt = 1;; ++attempt) {
            context.attributes[kAttemptAttribute] = std::to_string(attempt);
            Expected<Buffer> outcome = next();
            if (outcome || !repeatable || attempt >= policy.max_attempts ||
                !is_retryable(outcome.error())) {
                return outcome;
            }
            hooks.sleep(hooks.backoff(ceiling));
            const auto grown = static_cast<std::int64_t>(ceiling.count()) * policy.multiplier;
            ceiling = std::chrono::milliseconds(
                std::min<std::int64_t>(grown, policy.max_backoff.count()));
        }
    };
}

// Declares a call safe to repeat without an idempotency key. A link, not a flag, because
// the decision belongs to whoever knows what the handler does.
inline Interceptor make_idempotent_marker() {
    return [](CallContext& context, const Next& next) -> Expected<Buffer> {
        context.attributes[kIdempotentAttribute] = "1";
        return next();
    };
}

}  // namespace tinyrpc::rpc

#endif  // TINYRPC_RPC_RETRY_HPP
