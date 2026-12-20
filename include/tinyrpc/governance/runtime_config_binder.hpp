#ifndef TINYRPC_GOVERNANCE_RUNTIME_CONFIG_BINDER_HPP
#define TINYRPC_GOVERNANCE_RUNTIME_CONFIG_BINDER_HPP

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "tinyrpc/governance/circuit_breaker.hpp"
#include "tinyrpc/governance/identity_limiter.hpp"
#include "tinyrpc/governance/rate_limiter.hpp"

namespace tinyrpc::governance {

// The order a snapshot is applied in. A key is applied in its phase, phases run in ascending
// order, and keys inside one phase keep the order they were registered in. The point of the
// order is that nothing is ever judged by a value the process has not adopted yet: a ceiling
// is raised before the thing that reads it, and a guard is armed before the limits it
// protects move.
enum class ConfigPhase : std::uint8_t {
    // Token buckets and identity quotas. They only ever refuse, so moving them first cannot
    // turn a request that would have been admitted into a failure.
    LIMIT = 0,
    // Breakers. They decide on the next call rather than inside one, so arming them before
    // the limits move is enough.
    GUARD = 1,
    // Placement: endpoint weights, accept placement. Last, because a moved weight only
    // matters once the limits and guards that feed it are current.
    PLACEMENT = 2,
};

// One configuration key, split into the half that decides and the half that changes
// something. `check` must be pure -- it is run for every key in the snapshot, in order, and
// the process is only touched afterwards, so a snapshot that fails anywhere leaves every
// component on the value it already had. `commit` therefore sees a value `check` accepted
// and does not have to parse again.
struct RuntimeConfigEntry {
    std::string key;
    ConfigPhase phase = ConfigPhase::LIMIT;
    std::function<std::optional<std::string>(std::string_view)> check;
    std::function<void(std::string_view)> commit;
};

// The facade an application hands its live objects to, so that POST /admin/config changes
// them without the application writing an adapter per component.
//
// It exists because ConfigApplier -- the key -> adopter map the admin plane already drives --
// applies keys one at a time as it meets them: an operator who posts a snapshot whose second
// key is malformed has already had the first one take effect, and there is no record of which
// key was refused beyond a log line. This binder does the same job in two passes and reports
// the refusal, so the answer to the admin request is the truth about the process.
class RuntimeConfigBinder {
public:
    struct Rejection {
        std::string key;
        std::string reason;
    };

    struct Result {
        std::uint64_t version = 0;
        std::size_t applied = 0;
        // Keys the snapshot carried that nothing in this process adopts.
        std::vector<std::string> unadopted;
        // Keys that were refused. When this is not empty, nothing was applied.
        std::vector<Rejection> rejections;

        bool ok() const { return rejections.empty(); }
    };

    void on(RuntimeConfigEntry entry) {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_.push_back(std::move(entry));
        // A later registration for the same key replaces the earlier one instead of applying
        // twice: an application that re-registers after a restart of one component would
        // otherwise leave the snapshot applying to a dead object.
        for (std::size_t index = 0; index + 1 < entries_.size();) {
            if (entries_[index].key == entries_.back().key) {
                entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(index));
                continue;
            }
            ++index;
        }
    }

    // Applies a whole snapshot on the caller's thread and returns after every commit has run,
    // so an admin request can answer with the state the process is actually in.
    Result apply(std::uint64_t version, const std::map<std::string, std::string>& config) {
        Result result;
        result.version = version;

        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<const RuntimeConfigEntry*> planned;
        planned.reserve(config.size());
        for (const auto& [key, value] : config) {
            const RuntimeConfigEntry* found = nullptr;
            for (const RuntimeConfigEntry& entry : entries_) {
                if (entry.key == key) {
                    found = &entry;
                    break;
                }
            }
            if (found == nullptr) {
                result.unadopted.push_back(key);
                continue;
            }
            if (const auto reason = found->check(value)) {
                result.rejections.push_back(Rejection{key, *reason});
                continue;
            }
            planned.push_back(found);
        }

        // Nothing has been touched yet: a snapshot with one bad key leaves the process on the
        // values it had, which is the promise the admin plane makes when it answers 400.
        if (!result.ok()) {
            return result;
        }

        std::stable_sort(planned.begin(), planned.end(),
                         [](const RuntimeConfigEntry* left, const RuntimeConfigEntry* right) {
                             return static_cast<std::uint8_t>(left->phase) <
                                    static_cast<std::uint8_t>(right->phase);
                         });
        for (const RuntimeConfigEntry* entry : planned) {
            entry->commit(config.at(entry->key));
            ++result.applied;
        }
        return result;
    }

    std::size_t entry_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return entries_.size();
    }

private:
    mutable std::mutex mutex_;
    std::vector<RuntimeConfigEntry> entries_;
};

// Parsers for the text the admin plane stores. They are the same normalizations the config
// applier uses, kept here so a caller can build an entry without including internal headers.
namespace runtime_config {

inline bool parse_int(std::string_view normalized, std::int64_t& out) {
    const char* first = normalized.data();
    const char* last = first + normalized.size();
    std::int64_t parsed = 0;
    const auto result = std::from_chars(first, last, parsed);
    if (result.ec != std::errc() || result.ptr != last) {
        return false;
    }
    out = parsed;
    return true;
}

inline bool parse_double(std::string_view normalized, double& out) {
    const std::string text(normalized);
    char* end = nullptr;
    const double value = std::strtod(text.c_str(), &end);
    if (end == nullptr || *end != '\0' || end == text.c_str()) {
        return false;
    }
    out = value;
    return true;
}

inline std::string parse_text(std::string_view normalized) {
    if (normalized.size() >= 2 && normalized.front() == '"' && normalized.back() == '"') {
        return std::string(normalized.substr(1, normalized.size() - 2));
    }
    return std::string(normalized);
}

inline std::optional<std::string> reject(const char* wanted) {
    return std::string(wanted);
}

}  // namespace runtime_config

// The live knobs of a circuit breaker: the threshold that opens it and the window it stays
// open for. The breaker reads both atomically, so a call already inside on_failure() decides
// against whichever value it loads -- the next failure is judged by the new one.
inline std::vector<RuntimeConfigEntry> circuit_breaker_entries(
    std::shared_ptr<CircuitBreaker> breaker, std::string prefix = "circuit_breaker.") {
    std::vector<RuntimeConfigEntry> entries;
    if (breaker == nullptr) {
        return entries;
    }
    RuntimeConfigEntry threshold;
    threshold.key = prefix + "failure_threshold";
    threshold.phase = ConfigPhase::GUARD;
    threshold.check = [](std::string_view value) -> std::optional<std::string> {
        std::int64_t parsed = 0;
        if (!runtime_config::parse_int(value, parsed) || parsed < 1) {
            return runtime_config::reject("a positive integer");
        }
        return std::nullopt;
    };
    threshold.commit = [breaker](std::string_view value) {
        std::int64_t parsed = 0;
        runtime_config::parse_int(value, parsed);
        breaker->set_failure_threshold(static_cast<std::uint32_t>(parsed));
    };
    entries.push_back(std::move(threshold));

    RuntimeConfigEntry window;
    window.key = prefix + "open_window_ms";
    window.phase = ConfigPhase::GUARD;
    window.check = [](std::string_view value) -> std::optional<std::string> {
        std::int64_t parsed = 0;
        if (!runtime_config::parse_int(value, parsed) || parsed < 1) {
            return runtime_config::reject("a positive millisecond count");
        }
        return std::nullopt;
    };
    window.commit = [breaker](std::string_view value) {
        std::int64_t parsed = 0;
        runtime_config::parse_int(value, parsed);
        breaker->set_open_duration_ms(static_cast<std::uint32_t>(parsed));
    };
    entries.push_back(std::move(window));
    return entries;
}

// The live knobs of a token bucket. A running bucket keeps its tokens: only the refill rate
// and the ceiling move, so raising the limit does not also hand every caller a fresh burst.
inline std::vector<RuntimeConfigEntry> rate_limiter_entries(
    std::shared_ptr<TokenBucketRateLimiter> limiter, std::string prefix = "rate_limiter.") {
    std::vector<RuntimeConfigEntry> entries;
    if (limiter == nullptr) {
        return entries;
    }
    RuntimeConfigEntry rate;
    rate.key = prefix + "rate_per_second";
    rate.phase = ConfigPhase::LIMIT;
    rate.check = [](std::string_view value) -> std::optional<std::string> {
        double parsed = 0.0;
        if (!runtime_config::parse_double(value, parsed) || !(parsed > 0.0)) {
            return runtime_config::reject("a positive number");
        }
        return std::nullopt;
    };
    rate.commit = [limiter](std::string_view value) {
        double parsed = 0.0;
        runtime_config::parse_double(value, parsed);
        limiter->set_rate_per_second(parsed);
    };
    entries.push_back(std::move(rate));

    RuntimeConfigEntry burst;
    burst.key = prefix + "burst";
    burst.phase = ConfigPhase::LIMIT;
    burst.check = [](std::string_view value) -> std::optional<std::string> {
        double parsed = 0.0;
        if (!runtime_config::parse_double(value, parsed) || parsed < 1.0) {
            return runtime_config::reject("at least one token");
        }
        return std::nullopt;
    };
    burst.commit = [limiter](std::string_view value) {
        double parsed = 0.0;
        runtime_config::parse_double(value, parsed);
        limiter->set_burst_capacity(parsed);
    };
    entries.push_back(std::move(burst));
    return entries;
}

// The live knobs of the per identity quota. A running identity keeps its tokens, so raising
// the quota does not hand every tenant a fresh burst at the same instant.
inline std::vector<RuntimeConfigEntry> identity_limiter_entries(
    std::shared_ptr<IdentityRateLimiter> limiter, std::string prefix = "rate_limiter.identity_") {
    std::vector<RuntimeConfigEntry> entries;
    if (limiter == nullptr) {
        return entries;
    }
    RuntimeConfigEntry rate;
    rate.key = prefix + "rate_per_second";
    rate.phase = ConfigPhase::LIMIT;
    rate.check = [](std::string_view value) -> std::optional<std::string> {
        double parsed = 0.0;
        if (!runtime_config::parse_double(value, parsed) || !(parsed > 0.0)) {
            return runtime_config::reject("a positive number");
        }
        return std::nullopt;
    };
    rate.commit = [limiter](std::string_view value) {
        double parsed = 0.0;
        runtime_config::parse_double(value, parsed);
        limiter->set_rate_per_second(parsed);
    };
    entries.push_back(std::move(rate));

    RuntimeConfigEntry burst;
    burst.key = prefix + "burst";
    burst.phase = ConfigPhase::LIMIT;
    burst.check = [](std::string_view value) -> std::optional<std::string> {
        double parsed = 0.0;
        if (!runtime_config::parse_double(value, parsed) || parsed < 1.0) {
            return runtime_config::reject("at least one token");
        }
        return std::nullopt;
    };
    burst.commit = [limiter](std::string_view value) {
        double parsed = 0.0;
        runtime_config::parse_double(value, parsed);
        limiter->set_burst_capacity(parsed);
    };
    entries.push_back(std::move(burst));

    RuntimeConfigEntry keys;
    keys.key = prefix + "max_keys";
    keys.phase = ConfigPhase::LIMIT;
    keys.check = [](std::string_view value) -> std::optional<std::string> {
        std::int64_t parsed = 0;
        if (!runtime_config::parse_int(value, parsed) || parsed < 1) {
            return runtime_config::reject("a positive integer");
        }
        return std::nullopt;
    };
    keys.commit = [limiter](std::string_view value) {
        std::int64_t parsed = 0;
        runtime_config::parse_int(value, parsed);
        limiter->set_max_keys(static_cast<std::size_t>(parsed));
    };
    entries.push_back(std::move(keys));
    return entries;
}

// Registers every entry a bundle carries, so a caller can bind one component with one call.
inline void bind(RuntimeConfigBinder& binder, std::vector<RuntimeConfigEntry> entries) {
    for (RuntimeConfigEntry& entry : entries) {
        binder.on(std::move(entry));
    }
}

}  // namespace tinyrpc::governance

#endif  // TINYRPC_GOVERNANCE_RUNTIME_CONFIG_BINDER_HPP
