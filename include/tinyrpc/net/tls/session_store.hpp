#ifndef TINYRPC_NET_TLS_SESSION_STORE_HPP
#define TINYRPC_NET_TLS_SESSION_STORE_HPP

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/metrics/registry.hpp"

namespace tinyrpc::tls {

// The metric names this store publishes. Spelled once so a dashboard, the code and a test agree:
// `result` on the handshake family tells a resumption from a full handshake, `event` on the cache
// family says where an entry went, and the gauge is how many peers the process is holding
// material for right now.
inline constexpr std::string_view TLS_SESSION_HANDSHAKES_TOTAL =
    "tinyrpc_tls_session_handshakes_total";
inline constexpr std::string_view TLS_SESSION_CACHE_EVENTS_TOTAL =
    "tinyrpc_tls_session_cache_events_total";
inline constexpr std::string_view TLS_SESSION_CACHE_ENTRIES = "tinyrpc_tls_session_cache_entries";

// What identifies a peer for the purpose of reusing one of its sessions.
//
// The key is the address this process dialed, the name it presented in SNI, and the protocols
// it offered -- three things a connection decides for itself, and the only three that make a
// session belong to "the same conversation partner". Nothing about trust is here: a resumed
// handshake still verifies the chain and the name, and material that arrives for a peer this
// connection would not have accepted fails to resume rather than skipping that check.
struct PeerKey {
    std::string host;
    std::uint16_t port = 0;
    // The SNI name, empty when the connection sends none.
    std::string server_name;
    // The ALPN offer in preference order, joined the way the wire carries it. A different
    // offer is a different key on purpose: a resumed session fixes the protocol that was
    // negotiated last time, so offering a different list and reusing anyway would hand the
    // connection a protocol it did not ask for.
    std::string alpn_offer;

    bool operator==(const PeerKey& other) const noexcept {
        return host == other.host && port == other.port && server_name == other.server_name &&
               alpn_offer == other.alpn_offer;
    }

    bool operator!=(const PeerKey& other) const noexcept { return !(*this == other); }
};

struct PeerKeyHash {
    std::size_t operator()(const PeerKey& key) const noexcept {
        std::size_t hash = std::hash<std::string>{}(key.host);
        hash ^= std::hash<std::uint16_t>{}(key.port) + 0x9e3779b9U + (hash << 6U) + (hash >> 2U);
        hash ^=
            std::hash<std::string>{}(key.server_name) + 0x9e3779b9U + (hash << 6U) + (hash >> 2U);
        hash ^=
            std::hash<std::string>{}(key.alpn_offer) + 0x9e3779b9U + (hash << 6U) + (hash >> 2U);
        return hash;
    }
};

// Client side session material, kept per peer and bounded in both directions.
//
// A store is shared by everything in a process that dials the same peer -- a channel, an HTTP
// client, a second channel to the same port -- so the mutex is not incidental: connections are
// created from the caller's threads, and two of them may land here at once. Nothing in here is
// touched from a reactor.
//
// Both bounds matter, for different reasons. Entries are unbounded by nature (one per peer a
// process ever dialed) and a process talking to an autoscaled fleet dials thousands, so the
// entry bound is what keeps the map finite. Age matters because material outlives the ticket
// behind it: a session older than the server's ticket lifetime may be refused anyway, and
// keeping it only means asking for a resumption that cannot happen. Eviction is by oldest
// deadline -- the entry closest to being useless goes first.
class SessionStore {
public:
    // One entry: the material, and the moment after which it may no longer be offered.
    struct Entry {
        std::string material;
        std::chrono::steady_clock::time_point deadline;
    };

    // Counters. `hits` counts material handed out, `stored` counts handshakes that produced
    // material worth keeping, and the rest say where entries went: past their deadline, out of
    // the entry budget, or replaced by a newer session for the same peer. `resumed` and `full`
    // count finished handshakes, which is the pair a resumption rate is read against.
    struct Counters {
        std::uint64_t hits = 0;
        std::uint64_t misses = 0;
        std::uint64_t stored = 0;
        std::uint64_t expired = 0;
        std::uint64_t evicted = 0;
        std::uint64_t resumed = 0;
        std::uint64_t full = 0;
    };

    SessionStore() = default;
    SessionStore(const SessionStore&) = delete;
    SessionStore& operator=(const SessionStore&) = delete;

    // Takes the material stored for a peer and forgets it: material is offered to one
    // connection, and a copy kept here would be a second one to account for. Empty when
    // nothing is stored, when the entry has passed its deadline, or when an earlier offer
    // already consumed it.
    std::string take(const PeerKey& key) { return take(key, std::chrono::steady_clock::now()); }

    // Stores the material a just finished handshake produced. Overwrites what the peer had: a
    // session supersedes the one before it, and a server that rotated its ticket key makes the
    // older one unusable.
    void put(const PeerKey& key, std::string material) {
        put(key, std::move(material), std::chrono::steady_clock::now());
    }

    // The clock is a parameter so a test can age an entry without sleeping: a bound whose only
    // proof is a wait is a bound nobody runs.
    std::string take(const PeerKey& key, std::chrono::steady_clock::time_point now) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = entries_.find(key);
        if (found == entries_.end()) {
            ++counters_.misses;
            return {};
        }
        if (found->second.deadline <= now) {
            entries_.erase(found);
            ++counters_.expired;
            ++counters_.misses;
            return {};
        }
        std::string material = std::move(found->second.material);
        entries_.erase(found);
        ++counters_.hits;
        return material;
    }

    void put(const PeerKey& key, std::string material, std::chrono::steady_clock::time_point now) {
        if (material.empty()) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        drop_expired_locked(now);
        if (entries_.find(key) == entries_.end() &&
            entries_.size() >= RPC_TLS_SESSION_CACHE_MAX_ENTRIES) {
            evict_soonest_locked();
        }
        Entry& entry = entries_[key];
        entry.material = std::move(material);
        entry.deadline = now + std::chrono::seconds(RPC_TLS_SESSION_MAX_AGE_SECONDS);
        ++counters_.stored;
    }

    // Counts the handshake that just finished, where the answer actually is.
    void note_handshake(bool resumed) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (resumed) {
            ++counters_.resumed;
        } else {
            ++counters_.full;
        }
    }

    std::size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return entries_.size();
    }

    Counters counters() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return counters_;
    }

    // Publishes what this store has counted since the last call, so the numbers a deployment
    // reads on `/metrics` and the ones this store keeps cannot drift apart and cannot go backwards
    // on a restart-free process. Deltas rather than snapshots because the registry's counters are
    // monotonic and `result="resumed"` has to be usable in a ratio against `result="full"` even
    // when one of the two never happened -- a family that only appears once something resumes is
    // a dashboard with "no data" where it means zero.
    //
    // Call it from the seam that renders the scrape: `AdminServer::set_metrics_refresher` exists
    // for exactly this, and an application that pushes OTLP on its own timer calls it there.
    void publish_to(metrics::Registry& registry) {
        Counters totals;
        Counters delta;
        std::size_t entries = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            totals = counters_;
            entries = entries_.size();
            delta.hits = totals.hits - published_.hits;
            delta.misses = totals.misses - published_.misses;
            delta.stored = totals.stored - published_.stored;
            delta.expired = totals.expired - published_.expired;
            delta.evicted = totals.evicted - published_.evicted;
            delta.resumed = totals.resumed - published_.resumed;
            delta.full = totals.full - published_.full;
            published_ = totals;
        }
        note_counter(registry, "resumed", delta.resumed);
        note_counter(registry, "full", delta.full);
        note_event(registry, "hit", delta.hits);
        note_event(registry, "miss", delta.misses);
        note_event(registry, "stored", delta.stored);
        note_event(registry, "expired", delta.expired);
        note_event(registry, "evicted", delta.evicted);
        (void)registry.set_gauge(std::string(TLS_SESSION_CACHE_ENTRIES),
                                 "TLS client sessions held for a later dial, by this process",
                                 static_cast<double>(entries));
    }

private:
    static void note_counter(metrics::Registry& registry, std::string_view result,
                             std::uint64_t delta) {
        const auto sample =
            registry.series(std::string(TLS_SESSION_HANDSHAKES_TOTAL),
                            "TLS handshakes this process completed, by outcome",
                            metrics::Registry::Type::Counter, {{"result", std::string(result)}});
        if (sample) {
            sample.value()->add(delta);
        }
    }

    static void note_event(metrics::Registry& registry, std::string_view event,
                           std::uint64_t delta) {
        const auto sample = registry.series(
            std::string(TLS_SESSION_CACHE_EVENTS_TOTAL), "TLS client session cache events, by kind",
            metrics::Registry::Type::Counter, {{"event", std::string(event)}});
        if (sample) {
            sample.value()->add(delta);
        }
    }

    void drop_expired_locked(std::chrono::steady_clock::time_point now) {
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (it->second.deadline <= now) {
                it = entries_.erase(it);
                ++counters_.expired;
            } else {
                ++it;
            }
        }
    }

    void evict_soonest_locked() {
        if (entries_.empty()) {
            return;
        }
        auto soonest = entries_.begin();
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if (it->second.deadline < soonest->second.deadline) {
                soonest = it;
            }
        }
        entries_.erase(soonest);
        ++counters_.evicted;
    }

    mutable std::mutex mutex_;
    std::unordered_map<PeerKey, Entry, PeerKeyHash> entries_;
    Counters counters_;
    // What `publish_to` last handed out, so the next call adds only what happened since: the
    // registry's counters are monotonic, and a snapshot written into one would jump backwards the
    // moment the store kept counting.
    Counters published_;
};

}  // namespace tinyrpc::tls

#endif  // TINYRPC_NET_TLS_SESSION_STORE_HPP
