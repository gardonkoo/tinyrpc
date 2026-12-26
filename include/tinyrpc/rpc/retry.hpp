#ifndef TINYRPC_RPC_RETRY_HPP
#define TINYRPC_RPC_RETRY_HPP

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/internal/blocking.hpp"

namespace tinyrpc::rpc {

// Attribute a caller sets to declare its call safe to repeat. The idempotency key in the
// metadata says the same thing for a mutating call and is what a server can dedup on; this
// flag is the case of a call that has no side effect at all and needs no key.
inline constexpr char kIdempotentAttribute[] = "call.idempotent";

// Attribute the retry link writes before each repeat, so an outer link or a log line can
// tell the first attempt from the third. 1 on the first attempt.
inline constexpr char kAttemptAttribute[] = "call.attempt";

// How a repeat spends the time before the next attempt.
enum class WaitMode {
    // Park the calling thread for the backoff. What a caller that owns its thread wants:
    // the spacing is what keeps a burst of failures from rebuilding itself.
    sleep,
    // Do not wait at all. For a link installed where the thread is shared with work that
    // is not this call's. Attempts then leave back to back, which the attempt limit, the
    // retry budget and the caller's deadline still bound.
    none,
};

struct RetryPolicy {
    // Total attempts, not retries: 3 means one call and at most two repeats.
    std::uint32_t max_attempts = 3;
    std::chrono::milliseconds initial_backoff{50};
    std::chrono::milliseconds max_backoff{500};
    // Growth factor of the backoff ceiling between attempts.
    std::uint32_t multiplier = 2;
    WaitMode wait = WaitMode::sleep;
    // Whether the backoff may be spent out of the caller's own deadline. When the metadata
    // carries one, a pause that does not fit in the time left is not waited out: the error
    // the call already has is more useful to the caller than a later one. Turn it off only
    // for a link whose calls never set a deadline.
    bool honour_deadline = true;
};

// The errors a repeat can actually fix: the peer went away, one of its budgets was spent, or
// the transport closed under the frame. Deliberately not DEADLINE_EXCEEDED — the budget is
// already spent — and not anything that describes the request itself, because repeating a
// request the peer found unacceptable only spends the budget again.
//
// RESOURCE_EXHAUSTED is here with OVERLOADED: the two statuses tell a caller which situation it
// is in, not whether asking again is the right move -- for both it is.
inline constexpr bool is_retryable(ErrorCode error) noexcept {
    return error == ErrorCode::OVERLOADED || error == ErrorCode::RESOURCE_EXHAUSTED ||
           error == ErrorCode::CONNECTION_CLOSED || error == ErrorCode::CONNECTION_TIMEOUT;
}

// Whether a pause still fits before the caller's deadline. The metadata carries an absolute
// unix millisecond deadline rather than a relative timeout, precisely so it survives queueing,
// so the comparison is against the same clock. A pause that would consume what is left is
// refused as well: a retry that cannot be attempted inside the budget is the same late error
// with extra payload on the wire.
inline bool wait_fits_deadline(const codec::FrameMetadata& metadata,
                               std::chrono::milliseconds pause) noexcept {
    if (!metadata.deadline_unix_ms.has_value()) {
        return true;
    }
    const std::int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
    const std::int64_t deadline = static_cast<std::int64_t>(*metadata.deadline_unix_ms);
    return deadline > now && deadline - now > pause.count();
}

// A retry multiplies the load a caller puts on a backend that is already struggling, and
// every client doing it at once turns a wobble into an outage. The budget is the limit on
// that amplification: a retry spends a token, a successful call earns a fraction of one, so
// a client can only retry as much as its own success rate pays for.
struct RetryBudgetPolicy {
    // Ceiling of the bucket, and the balance it starts with.
    std::uint32_t max_tokens = RETRY_BUDGET_MAX_TOKENS;
    // Tokens earned by one successful call, in percent of a token (10 = a tenth).
    std::uint32_t token_ratio_percent = RETRY_BUDGET_TOKEN_RATIO_PERCENT;
    // Share of the bucket retries may not spend: the last half is a reserve, which is what
    // keeps a single burst of failures from consuming the budget a healthy client earned.
    std::uint32_t floor_percent = RETRY_BUDGET_FLOOR_PERCENT;
};

// Thread safe: one budget is shared by every retry link of a client, and those links run on
// whatever thread the caller is on. Balances are kept in thousandths of a token so the ratio
// can be a fraction; one token buys one retry.
class RetryBudget {
public:
    static constexpr std::uint64_t MILLI_TOKENS_PER_TOKEN = 1000;

    explicit RetryBudget(RetryBudgetPolicy policy = RetryBudgetPolicy{})
        : policy_(normalise(policy)),
          max_milli_(static_cast<std::uint64_t>(policy_.max_tokens) * MILLI_TOKENS_PER_TOKEN),
          floor_milli_(max_milli_ * policy_.floor_percent / 100U),
          earn_milli_(static_cast<std::uint64_t>(policy_.token_ratio_percent) * 10U),
          milli_tokens_(max_milli_) {}

    // One retry, if the balance is above the reserve. A caller that is denied does not retry:
    // the original error is the honest answer at that point.
    bool try_acquire() noexcept {
        std::uint64_t current = milli_tokens_.load(std::memory_order_relaxed);
        while (true) {
            if (current <= floor_milli_) {
                return false;
            }
            const std::uint64_t next = current >= floor_milli_ + MILLI_TOKENS_PER_TOKEN
                                           ? current - MILLI_TOKENS_PER_TOKEN
                                           : floor_milli_;
            if (milli_tokens_.compare_exchange_weak(current, next, std::memory_order_relaxed)) {
                return true;
            }
        }
    }

    // Earned by a call that came back, whatever it returned in the end: the ratio is about
    // the client's health, and a link that reports only successes would starve a client whose
    // calls mostly work.
    void record_success() noexcept {
        std::uint64_t current = milli_tokens_.load(std::memory_order_relaxed);
        while (true) {
            if (current >= max_milli_) {
                return;
            }
            const std::uint64_t next =
                max_milli_ - current <= earn_milli_ ? max_milli_ : current + earn_milli_;
            if (milli_tokens_.compare_exchange_weak(current, next, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    // Whole tokens left, rounded down: a caller reading this wants a number to log, not the
    // internal thousandths.
    std::uint32_t available_tokens() const noexcept {
        return static_cast<std::uint32_t>(milli_tokens_.load(std::memory_order_relaxed) /
                                          MILLI_TOKENS_PER_TOKEN);
    }

    // Refills to the ceiling. The budget has no other way to recover from a period where
    // nothing succeeded, and an operator draining a client wants a defined starting point.
    void reset() noexcept { milli_tokens_.store(max_milli_, std::memory_order_relaxed); }

    const RetryBudgetPolicy& policy() const noexcept { return policy_; }

private:
    static RetryBudgetPolicy normalise(RetryBudgetPolicy policy) noexcept {
        if (policy.max_tokens == 0) {
            policy.max_tokens = 1;
        }
        if (policy.token_ratio_percent > 100) {
            policy.token_ratio_percent = 100;
        }
        if (policy.floor_percent > 100) {
            policy.floor_percent = 100;
        }
        return policy;
    }

    RetryBudgetPolicy policy_;
    std::uint64_t max_milli_ = 0;
    std::uint64_t floor_milli_ = 0;
    std::uint64_t earn_milli_ = 0;
    std::atomic<std::uint64_t> milli_tokens_;
};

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
// A budget, when given, is what the repeat has to be paid for with: the link asks for a token
// before every retry and earns one back on every call that returns, so a client whose calls
// succeed keeps its ability to retry and one that is failing everywhere loses it. Without a
// budget the policy is the only bound, which is what a single channel wants.
//
// A retry link on a channel repeats on the same channel, and the repeated attempt redials the
// transport when the failure dropped it: connecting is part of the attempt, not of the call, so
// a peer that hung up does not turn a repeatable call into a caller-visible error. What this link
// cannot do is re-select a node, because selection needs the pool and the pool belongs to the
// client: rerunning selection is the client-level link, with the same policy.
inline Interceptor make_retry_interceptor(RetryPolicy policy, RetryHooks hooks = {},
                                          std::shared_ptr<RetryBudget> budget = nullptr) {
    if (!hooks.backoff || !hooks.sleep) {
        RetryHooks defaults = default_retry_hooks();
        if (!hooks.backoff) {
            hooks.backoff = std::move(defaults.backoff);
        }
        if (!hooks.sleep) {
            hooks.sleep = std::move(defaults.sleep);
        }
    }
    return [policy, hooks = std::move(hooks), budget = std::move(budget)](
               CallContext& context, const Next& next) -> Expected<Buffer> {
        const bool repeatable = context.metadata.idempotency_key.has_value() ||
                                context.attributes.count(kIdempotentAttribute) != 0;
        std::chrono::milliseconds ceiling = policy.initial_backoff;
        for (std::uint32_t attempt = 1;; ++attempt) {
            context.attributes[kAttemptAttribute] = std::to_string(attempt);
            Expected<Buffer> outcome = next();
            if (outcome || !repeatable || attempt >= policy.max_attempts ||
                !is_retryable(outcome.error())) {
                if (outcome && budget) {
                    budget->record_success();
                }
                return outcome;
            }
            if (budget && !budget->try_acquire()) {
                // The client has spent more retries than its own success rate paid for.
                // Reporting the failure as it stands is what keeps a struggling backend from
                // being held up by its callers.
                return outcome;
            }
            // The ceiling is drawn from, then two things can still refuse the wait: a pause
            // that does not fit inside the caller's deadline is not a retry but a later error,
            // and a thread that promised not to park may not wait out any backoff at all.
            const std::chrono::milliseconds pause = hooks.backoff(ceiling);
            if (policy.wait == WaitMode::sleep && pause.count() > 0) {
                if (policy.honour_deadline && !wait_fits_deadline(context.metadata, pause)) {
                    return outcome;
                }
                if (::tinyrpc::util::internal::blocking_forbidden()) {
                    TINYRPC_LOG_DEBUG("repeating without a wait: this thread must not block");
                } else {
                    hooks.sleep(pause);
                }
            }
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
