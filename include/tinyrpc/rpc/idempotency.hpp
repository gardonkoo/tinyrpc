#ifndef TINYRPC_RPC_IDEMPOTENCY_HPP
#define TINYRPC_RPC_IDEMPOTENCY_HPP

#include <chrono>
#include <cstddef>
#include <functional>
#include <iterator>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "tinyrpc/expected.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/util/buffer.hpp"

namespace tinyrpc::rpc {

// Attribute the idempotency link sets when it answered from memory instead of running the
// handler, so a log line or a metrics label can tell a replay from a first execution.
inline constexpr char kReplayedAttribute[] = "call.replayed";

// A bounded memory of what a repeated call already answered. Keys are namespaced by
// service and method by the link below, so two services that mint the same key by
// accident do not collide.
//
// The honest limit, and the one to read before relying on it: this dedups a repeat within
// the TTL on this process. It is not exactly-once — a peer that retries after the answer
// was evicted, or against another replica, runs the handler again.
class IdempotencyStore {
public:
    using Clock = std::chrono::steady_clock;
    using Now = std::function<Clock::time_point()>;

    struct Options {
        // Entries kept at most; the eviction order is least recently used.
        std::size_t capacity = 4096;
        // How long an answer stays replayable. Past it, a repeat runs the handler again.
        std::chrono::milliseconds ttl{600'000};
        // Injectable for a test; empty means steady_clock::now().
        Now now;
    };

    // Two constructors rather than a default argument: Options is not complete yet at
    // this point in the class, so its member initializers cannot be used here.
    IdempotencyStore();

    explicit IdempotencyStore(Options options);

    // The answer remembered for this key, if it is still inside the TTL. A hit also makes
    // the entry the most recently used one.
    std::optional<Expected<Buffer>> lookup(std::string_view key);

    // Remembers a successful answer. A failure is not remembered: a stored failure would
    // make a transient error permanent for the life of the entry.
    void remember(std::string_view key, const Expected<Buffer>& outcome);

    std::size_t size() const;

private:
    struct Entry {
        Expected<Buffer> outcome;
        Clock::time_point expires;
    };

    using Index =
        std::unordered_map<std::string, std::pair<std::list<std::string>::iterator, Entry>>;

    Clock::time_point now() const { return options_.now ? options_.now() : Clock::now(); }

    // Drops expired entries from the back of the recency list, under capacity pressure
    // only: a lookup already drops the entry it finds expired, so this sweep reclaims
    // memory rather than enforcing the TTL.
    void evict_expired();

    mutable std::mutex mutex_;
    Options options_;
    std::list<std::string> order_;  // front is the most recently used key
    Index entries_;
};

inline IdempotencyStore::IdempotencyStore() : IdempotencyStore(Options{}) {}

inline IdempotencyStore::IdempotencyStore(Options options) : options_(std::move(options)) {
    if (options_.capacity == 0) {
        // A store that holds nothing would replay nothing while still locking on every
        // call; zero means "remember one", the smallest useful capacity.
        options_.capacity = 1;
    }
}

inline std::optional<Expected<Buffer>> IdempotencyStore::lookup(std::string_view key) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = entries_.find(std::string(key));
    if (found == entries_.end()) {
        return std::nullopt;
    }
    if (now() >= found->second.second.expires) {
        order_.erase(found->second.first);
        entries_.erase(found);
        return std::nullopt;
    }
    order_.splice(order_.begin(), order_, found->second.first);
    return found->second.second.outcome;
}

inline void IdempotencyStore::remember(std::string_view key, const Expected<Buffer>& outcome) {
    if (!outcome) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string owned(key);
    const Entry entry{outcome, now() + options_.ttl};
    const auto found = entries_.find(owned);
    if (found != entries_.end()) {
        found->second.second = entry;
        order_.splice(order_.begin(), order_, found->second.first);
        return;
    }
    order_.push_front(owned);
    entries_.emplace(owned, std::make_pair(order_.begin(), entry));
    evict_expired();
    while (entries_.size() > options_.capacity && !order_.empty()) {
        const std::string& victim = order_.back();
        entries_.erase(victim);
        order_.pop_back();
    }
}

inline std::size_t IdempotencyStore::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

inline void IdempotencyStore::evict_expired() {
    const Clock::time_point current = now();
    // From the back, because the front is the entry a repeat is most likely to want.
    while (!order_.empty()) {
        const auto back = std::prev(order_.end());
        const auto found = entries_.find(*back);
        if (found == entries_.end() || current < found->second.second.expires) {
            return;
        }
        entries_.erase(found);
        order_.pop_back();
    }
}

// Replays the first answer for a call that carries an idempotency key, and only for a call
// that succeeded. Installing this link is how a service declares its handler safe to
// dedup: a handler whose side effects cannot be repeated should not be behind it.
inline Interceptor make_idempotency_interceptor(std::shared_ptr<IdempotencyStore> store) {
    return [store = std::move(store)](CallContext& context, const Next& next) -> Expected<Buffer> {
        const std::optional<std::string>& key = context.metadata.idempotency_key;
        if (!key.has_value()) {
            return next();
        }
        // The key is opaque bytes, so it is joined with separators rather than formatted:
        // a key that happens to contain a '.' must not be able to name another method.
        std::string dedup(context.service);
        dedup.push_back('/');
        dedup.append(context.method);
        dedup.push_back('#');
        dedup.append(*key);

        std::optional<Expected<Buffer>> remembered = store->lookup(dedup);
        if (remembered.has_value()) {
            context.attributes[kReplayedAttribute] = "1";
            return std::move(*remembered);
        }
        Expected<Buffer> outcome = next();
        if (outcome) {
            store->remember(dedup, outcome);
        }
        return outcome;
    };
}

}  // namespace tinyrpc::rpc

#endif  // TINYRPC_RPC_IDEMPOTENCY_HPP
