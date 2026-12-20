#ifndef TINYRPC_GOVERNANCE_CONFIG_APPLY_HPP
#define TINYRPC_GOVERNANCE_CONFIG_APPLY_HPP

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/governance/circuit_breaker.hpp"
#include "tinyrpc/governance/edge_policy.hpp"
#include "tinyrpc/governance/identity_limiter.hpp"
#include "tinyrpc/governance/rate_limiter.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/log/logger.hpp"

namespace tinyrpc::governance {

namespace internal {

// Reads one normalized admin value -- the text the admin plane stores, so a JSON string
// keeps its quotes -- into the type the adopter wants. A parse failure is reported rather
// than silently defaulted: an operator who wrote "abc" for a threshold should see that it
// did not take, not a component that quietly kept its old one.
inline bool parse_config_int(std::string_view normalized, std::int64_t& out) {
    const char* first = normalized.data();
    const char* last = first + normalized.size();
    const auto parsed = std::from_chars(first, last, out);
    return parsed.ec == std::errc() && parsed.ptr == last;
}

inline bool parse_config_double(std::string_view normalized, double& out) {
    // from_chars for floating point is C++17 but not implemented everywhere; a strtod
    // over a copied string is the portable form, and the value is already range checked
    // by the admin plane before it reaches here.
    const std::string text(normalized);
    char* end = nullptr;
    const double value = std::strtod(text.c_str(), &end);
    if (end == nullptr || *end != '\0' || end == text.c_str()) {
        return false;
    }
    out = value;
    return true;
}

inline std::string parse_config_text(std::string_view normalized) {
    if (normalized.size() >= 2 && normalized.front() == '"' && normalized.back() == '"') {
        return std::string(normalized.substr(1, normalized.size() - 2));
    }
    return std::string(normalized);
}

}  // namespace internal

// Turns an admin configuration change into changes in the components that are running.
//
// Until this existed, POST /admin/config replaced the admin plane's snapshot and bumped
// its version, and the components that had been built at startup kept the values they
// were constructed with -- a version number that recorded a change nothing adopted. The
// applier is the missing half: it owns key -> adopter, and one call applies a whole
// snapshot in one pass. A key with no adopter is reported instead of ignored, because a
// silent no-op is exactly the failure this class exists to end.
class ConfigApplier {
public:
    using Adopter = std::function<void(std::uint64_t version, std::string_view value)>;

    struct Result {
        std::uint64_t version = 0;
        std::size_t adopted = 0;
        // Keys the snapshot carried that nothing in this process adopts.
        std::vector<std::string> unadopted;
    };

    void on(std::string key, Adopter adopter) {
        std::lock_guard<std::mutex> lock(mutex_);
        adopters_[std::move(key)] = std::move(adopter);
    }

    // Applies every key it knows, on the caller's thread. Returns after all adopters have
    // run, so a caller can answer the admin request knowing the components are current.
    Result apply(std::uint64_t version, const std::map<std::string, std::string>& config) {
        Result result;
        result.version = version;
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [key, value] : config) {
            const auto iterator = adopters_.find(key);
            if (iterator == adopters_.end()) {
                result.unadopted.push_back(key);
                continue;
            }
            iterator->second(version, value);
            ++result.adopted;
        }
        return result;
    }

    std::size_t adopter_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return adopters_.size();
    }

private:
    mutable std::mutex mutex_;
    std::map<std::string, Adopter> adopters_;
};

namespace internal {

// Wires the circuit breaker's two live knobs. The breaker reads its threshold atomically,
// so a call already inside on_failure() decides against whichever value it loads -- the
// next failure is judged by the new one, which is the promise E4 makes.
inline void attach_circuit_breaker(ConfigApplier& applier, std::shared_ptr<CircuitBreaker> breaker,
                                   std::string prefix = "circuit_breaker.") {
    if (breaker == nullptr) {
        return;
    }
    applier.on(prefix + "failure_threshold", [breaker](std::uint64_t version,
                                                       std::string_view value) {
        std::int64_t parsed = 0;
        if (!parse_config_int(value, parsed) || parsed < 1) {
            TINYRPC_LOG_ERROR(
                "config version %llu: failure_threshold '%s' is not a "
                "positive integer",
                static_cast<unsigned long long>(version), std::string(value).c_str());
            return;
        }
        breaker->set_failure_threshold(static_cast<std::uint32_t>(parsed));
        TINYRPC_LOG_INFO("config version %llu: circuit breaker threshold is now %lld",
                         static_cast<unsigned long long>(version), static_cast<long long>(parsed));
    });
    applier.on(prefix + "open_window_ms", [breaker](std::uint64_t version, std::string_view value) {
        std::int64_t parsed = 0;
        if (!parse_config_int(value, parsed) || parsed < 1) {
            TINYRPC_LOG_ERROR("config version %llu: open_window_ms '%s' is not a positive integer",
                              static_cast<unsigned long long>(version), std::string(value).c_str());
            return;
        }
        breaker->set_open_duration_ms(static_cast<std::uint32_t>(parsed));
        TINYRPC_LOG_INFO("config version %llu: circuit breaker open window is now %lldms",
                         static_cast<unsigned long long>(version), static_cast<long long>(parsed));
    });
}

// Wires the token bucket's rate and burst. A running bucket keeps its tokens; only the
// refill rate and the ceiling change, so an operator raising the limit does not also
// hand every caller a fresh burst.
inline void attach_rate_limiter(ConfigApplier& applier,
                                std::shared_ptr<TokenBucketRateLimiter> limiter,
                                std::string prefix = "rate_limiter.") {
    if (limiter == nullptr) {
        return;
    }
    applier.on(prefix + "rate_per_second",
               [limiter](std::uint64_t version, std::string_view value) {
                   double parsed = 0.0;
                   if (!parse_config_double(value, parsed) || !(parsed > 0.0)) {
                       TINYRPC_LOG_ERROR(
                           "config version %llu: rate_per_second '%s' is not a "
                           "positive number",
                           static_cast<unsigned long long>(version), std::string(value).c_str());
                       return;
                   }
                   limiter->set_rate_per_second(parsed);
                   TINYRPC_LOG_INFO("config version %llu: token bucket rate is now %.3f/s",
                                    static_cast<unsigned long long>(version), parsed);
               });
    applier.on(prefix + "burst", [limiter](std::uint64_t version, std::string_view value) {
        double parsed = 0.0;
        if (!parse_config_double(value, parsed) || parsed < 1.0) {
            TINYRPC_LOG_ERROR("config version %llu: burst '%s' is not at least one token",
                              static_cast<unsigned long long>(version), std::string(value).c_str());
            return;
        }
        limiter->set_burst_capacity(parsed);
        TINYRPC_LOG_INFO("config version %llu: token bucket burst is now %.3f",
                         static_cast<unsigned long long>(version), parsed);
    });
}

// Wires the per identity quota's three live knobs. A running identity keeps its tokens;
// only the refill rate, the ceiling and the table size change, so an operator raising the
// quota does not hand every tenant a fresh burst at the same instant.
inline void attach_identity_limiter(ConfigApplier& applier,
                                    std::shared_ptr<IdentityRateLimiter> limiter,
                                    std::string prefix = "rate_limiter.identity_") {
    if (limiter == nullptr) {
        return;
    }
    applier.on(prefix + "rate_per_second",
               [limiter](std::uint64_t version, std::string_view value) {
                   double parsed = 0.0;
                   if (!parse_config_double(value, parsed) || !(parsed > 0.0)) {
                       TINYRPC_LOG_ERROR(
                           "config version %llu: identity rate_per_second '%s' is not a "
                           "positive number",
                           static_cast<unsigned long long>(version), std::string(value).c_str());
                       return;
                   }
                   limiter->set_rate_per_second(parsed);
                   TINYRPC_LOG_INFO("config version %llu: identity bucket rate is now %.3f/s",
                                    static_cast<unsigned long long>(version), parsed);
               });
    applier.on(prefix + "burst", [limiter](std::uint64_t version, std::string_view value) {
        double parsed = 0.0;
        if (!parse_config_double(value, parsed) || parsed < 1.0) {
            TINYRPC_LOG_ERROR("config version %llu: identity burst '%s' is not at least one token",
                              static_cast<unsigned long long>(version), std::string(value).c_str());
            return;
        }
        limiter->set_burst_capacity(parsed);
        TINYRPC_LOG_INFO("config version %llu: identity bucket burst is now %.3f",
                         static_cast<unsigned long long>(version), parsed);
    });
    applier.on(prefix + "max_keys", [limiter](std::uint64_t version, std::string_view value) {
        std::int64_t parsed = 0;
        if (!parse_config_int(value, parsed) || parsed < 1) {
            TINYRPC_LOG_ERROR(
                "config version %llu: identity max_keys '%s' is not a positive integer",
                static_cast<unsigned long long>(version), std::string(value).c_str());
            return;
        }
        limiter->set_max_keys(static_cast<std::size_t>(parsed));
        TINYRPC_LOG_INFO("config version %llu: identity table holds at most %lld keys",
                         static_cast<unsigned long long>(version), static_cast<long long>(parsed));
    });
}

// Wires the edge policy's five live knobs. Everything goes through the policy's own
// `update`, so a running deployment keeps its buckets and its open connections: raising the
// per peer quota admits the next connection instead of re-counting the ones already open,
// and switching the policy off stops the refusals without dropping anybody mid-request.
//
// The read budget is here because the policy judges it: the keys reach the same object the
// read paths ask, so an operator who raises the budget stops the next close rather than
// waiting for a restart.
inline void attach_edge_policy(ConfigApplier& applier, std::shared_ptr<EdgePolicy> policy,
                               std::string prefix = "edge_policy.") {
    if (policy == nullptr) {
        return;
    }
    applier.on(prefix + "enabled", [policy](std::uint64_t version, std::string_view value) {
        const std::string text = parse_config_text(value);
        if (text != "true" && text != "false") {
            TINYRPC_LOG_ERROR("config version %llu: edge policy enabled '%s' is not a boolean",
                              static_cast<unsigned long long>(version), std::string(value).c_str());
            return;
        }
        const bool enabled = text == "true";
        policy->set_enabled(enabled);
        TINYRPC_LOG_INFO("config version %llu: edge policy is now %s",
                         static_cast<unsigned long long>(version), enabled ? "on" : "off");
    });
    applier.on(prefix + "max_connections_per_peer", [policy](std::uint64_t version,
                                                             std::string_view value) {
        std::int64_t parsed = 0;
        if (!parse_config_int(value, parsed) || parsed < 0) {
            TINYRPC_LOG_ERROR(
                "config version %llu: max_connections_per_peer '%s' is not a "
                "non-negative integer",
                static_cast<unsigned long long>(version), std::string(value).c_str());
            return;
        }
        EdgePolicyOptions options = policy->options();
        options.max_connections_per_peer = static_cast<std::size_t>(parsed);
        policy->update(options);
        TINYRPC_LOG_INFO("config version %llu: edge per peer connection quota is now %lld",
                         static_cast<unsigned long long>(version), static_cast<long long>(parsed));
    });
    applier.on(prefix + "requests_per_second",
               [policy](std::uint64_t version, std::string_view value) {
                   double parsed = 0.0;
                   if (!parse_config_double(value, parsed) || parsed < 0.0) {
                       TINYRPC_LOG_ERROR(
                           "config version %llu: requests_per_second '%s' is not a "
                           "non-negative number",
                           static_cast<unsigned long long>(version), std::string(value).c_str());
                       return;
                   }
                   EdgePolicyOptions options = policy->options();
                   options.requests_per_second = parsed;
                   policy->update(options);
                   TINYRPC_LOG_INFO("config version %llu: edge request quota is now %.3f/s",
                                    static_cast<unsigned long long>(version), parsed);
               });
    applier.on(prefix + "min_read_rate_bytes_per_second", [policy](std::uint64_t version,
                                                                   std::string_view value) {
        std::int64_t parsed = 0;
        if (!parse_config_int(value, parsed) || parsed < 0 || parsed > 1000000000) {
            TINYRPC_LOG_ERROR(
                "config version %llu: min_read_rate_bytes_per_second '%s' is not a "
                "byte count",
                static_cast<unsigned long long>(version), std::string(value).c_str());
            return;
        }
        EdgePolicyOptions options = policy->options();
        options.min_read_rate_bytes_per_second = static_cast<std::uint32_t>(parsed);
        policy->update(options);
        TINYRPC_LOG_INFO("config version %llu: edge read budget is now %lld B/s",
                         static_cast<unsigned long long>(version), static_cast<long long>(parsed));
    });
    applier.on(prefix + "read_progress_grace_ms", [policy](std::uint64_t version,
                                                           std::string_view value) {
        std::int64_t parsed = 0;
        if (!parse_config_int(value, parsed) || parsed < 0 || parsed > 3600000) {
            TINYRPC_LOG_ERROR(
                "config version %llu: read_progress_grace_ms '%s' is not a "
                "millisecond count",
                static_cast<unsigned long long>(version), std::string(value).c_str());
            return;
        }
        EdgePolicyOptions options = policy->options();
        options.read_progress_grace_ms = static_cast<std::uint32_t>(parsed);
        policy->update(options);
        TINYRPC_LOG_INFO("config version %llu: edge read window is now %lld ms",
                         static_cast<unsigned long long>(version), static_cast<long long>(parsed));
    });
}

// The fallback deadline an HTTP/2 call gets when the peer sends no `grpc-timeout`. Zero -- the
// default -- means such a call has none, which is the behaviour every deployment had before this
// key existed, so switching it on is a decision rather than an inherited surprise. The peer's own
// header is not a key: a client that bounded its call is obeyed whether or not the endpoint
// configured a fallback.
//
// The server is captured by reference because the deadline is its own option, not a policy of its
// own: whoever installs this must keep `server` alive for as long as the applier can apply, which
// is the same requirement the admin plane already carries for the objects it configures.
inline void attach_call_deadline(ConfigApplier& applier, http2::Http2Server& server,
                                 std::string prefix = "http2.") {
    applier.on(prefix + "default_call_deadline_ms", [&server](std::uint64_t version,
                                                              std::string_view value) {
        std::int64_t parsed = 0;
        if (!parse_config_int(value, parsed) || parsed < 0 || parsed > HTTP2_CALL_DEADLINE_MAX_MS) {
            TINYRPC_LOG_ERROR(
                "config version %llu: default_call_deadline_ms '%s' is not a "
                "millisecond count within [0, %u]",
                static_cast<unsigned long long>(version), std::string(value).c_str(),
                static_cast<unsigned>(HTTP2_CALL_DEADLINE_MAX_MS));
            return;
        }
        server.set_default_call_deadline_ms(static_cast<std::uint32_t>(parsed));
        TINYRPC_LOG_INFO("config version %llu: default call deadline is now %lld ms",
                         static_cast<unsigned long long>(version), static_cast<long long>(parsed));
    });
}

}  // namespace internal

}  // namespace tinyrpc::governance

#endif  // TINYRPC_GOVERNANCE_CONFIG_APPLY_HPP
