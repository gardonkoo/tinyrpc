#ifndef TINYRPC_HTTP2_INTERNAL_GRPC_TIMEOUT_HPP
#define TINYRPC_HTTP2_INTERNAL_GRPC_TIMEOUT_HPP

#include <cstdint>
#include <string>
#include <string_view>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"

namespace tinyrpc::http2::internal {

// The `grpc-timeout` header: a positive integer of at most eight digits followed by one unit
// character -- H, M, S for hours, minutes and seconds, m, u, n for milliseconds, microseconds
// and nanoseconds.
//
// The answer is a budget in milliseconds, rounded up, because a deadline below the clock's own
// granularity is one tick of patience rather than an instant expiry; `0S` is the same kind of
// value and gets one tick too, which is the soonest a sweep can honestly report it. Eight digits
// of hours is far past any call, so the result is capped at HTTP2_CALL_DEADLINE_MAX_MS rather
// than allowed to overflow the addition that turns it into an instant.
//
// A malformed value is refused rather than ignored: a peer that wrote a deadline and got it
// wrong meant to bound the call, and running it unbounded would silently unbound a call the
// peer already gave up on.
inline Expected<std::uint32_t> parse_grpc_timeout(std::string_view value) {
    if (value.size() < 2) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    const char unit = value.back();
    const std::string_view digits = value.substr(0, value.size() - 1);
    if (digits.size() > 8) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    std::uint64_t amount = 0;
    for (const char character : digits) {
        if (character < '0' || character > '9') {
            return ErrorCode::INVALID_ARGUMENT;
        }
        amount = amount * 10U + static_cast<std::uint64_t>(character - '0');
    }
    std::uint64_t budget_ms = 0;
    switch (unit) {
        case 'H':
            budget_ms = amount * 3600000U;
            break;
        case 'M':
            budget_ms = amount * 60000U;
            break;
        case 'S':
            budget_ms = amount * 1000U;
            break;
        case 'm':
            budget_ms = amount;
            break;
        case 'u':
            // Rounded up, so a budget under one millisecond is still one millisecond.
            budget_ms = (amount + 999U) / 1000U;
            break;
        case 'n':
            budget_ms = (amount + 999999U) / 1000000U;
            break;
        default:
            return ErrorCode::INVALID_ARGUMENT;
    }
    if (budget_ms == 0) {
        budget_ms = 1;
    }
    if (budget_ms > HTTP2_CALL_DEADLINE_MAX_MS) {
        budget_ms = HTTP2_CALL_DEADLINE_MAX_MS;
    }
    return static_cast<std::uint32_t>(budget_ms);
}

// The header a client sends, in the same unit alphabet the parser above reads. Seconds when the
// budget is whole seconds and milliseconds otherwise: those are the two units a caller can
// honour without a rounding step, and writing "1500m" instead of "2S" is what keeps a deadline
// from being rounded up out from under the caller.
//
// A zero budget is one tick of patience rather than no budget: the caller that passed zero meant
// "whatever the connection is configured with" further up, and by the time a value reaches here
// the honest answer is the soonest deadline a peer can act on.
inline std::string format_grpc_timeout(std::uint32_t timeout_ms) {
    const std::uint32_t budget = timeout_ms == 0 ? 1U : timeout_ms;
    if (budget % 1000U == 0) {
        return std::to_string(budget / 1000U) + "S";
    }
    return std::to_string(budget) + "m";
}

}  // namespace tinyrpc::http2::internal

#endif  // TINYRPC_HTTP2_INTERNAL_GRPC_TIMEOUT_HPP
