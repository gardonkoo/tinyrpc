#ifndef TINYRPC_GOVERNANCE_PEER_LIMITER_HPP
#define TINYRPC_GOVERNANCE_PEER_LIMITER_HPP

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/governance/rate_limiter.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/internal/lru_key_table.hpp"

namespace tinyrpc::governance {

// Why a call was shed, as a label value rather than a number: an operator reading a scrape
// should not have to learn that 0 means the block was too loud and 1 means one socket was
// holding too much.
inline constexpr char PEER_SHED_REASON_RATE[] = "rate";
inline constexpr char PEER_SHED_REASON_IN_FLIGHT[] = "in_flight";

// The block each family is counted under: the smallest one an operator hands a single machine.
inline constexpr unsigned PEER_KEY_V4_PREFIX = 24;
inline constexpr unsigned PEER_KEY_V6_PREFIX = 64;

// Turns a peer address into the key connections are counted under.
//
// One socket is not a peer: a client that opens a hundred connections is still one
// caller, and a limiter keyed by address literal is bypassed by the second connection and
// defeated by the thousandth. So an IPv4 address is reduced to its /24 and an IPv6
// address to its /64, and only the text that cannot be reduced that way (a unix peer, a
// hostname, a malformed address) is keyed verbatim. Empty input stays empty: there is
// nothing to count, and inventing a key would turn "unknown peer" into one shared bucket.
//
// The reduction is done on the address bytes, not on the text. A compressed v6 literal
// ("::1") carries no group boundary to chop at, and two spellings of one prefix are still
// one prefix -- parsing first means a peer cannot evade the bucket by writing its address
// differently, and it means ::ffff:a.b.c.d counts as the v4 peer it is rather than as a
// v6 block nothing else shares.
inline std::string peer_key(std::string_view peer) {
    if (peer.empty()) {
        return std::string();
    }
    const Expected<SocketAddress> parsed = make_socket_address(peer, 0);
    if (!parsed.has_value()) {
        return std::string(peer);
    }
    const SocketAddress address = without_v4_mapping(*parsed);
    const unsigned prefix = address.is_ipv4() ? PEER_KEY_V4_PREFIX : PEER_KEY_V6_PREFIX;
    const Expected<std::string> network = network_text(address, prefix);
    if (!network.has_value()) {
        return std::string(peer);
    }
    std::string key = network.value();
    key.push_back('/');
    key.append(std::to_string(prefix));
    return key;
}

struct PeerLimitOptions {
    // One bucket per aggregated peer key. The defaults are generous on purpose: this is a
    // shed for a peer that has stopped behaving, not a per-call quota -- per-method
    // capacity is the limiter that decides throughput.
    double rate_per_second = PEER_LIMIT_RATE_PER_SECOND;
    double burst = PEER_LIMIT_BURST;
    std::size_t max_keys = PEER_LIMIT_MAX_KEYS;
    // In-flight calls one connection may hold. Above this the connection is pushing
    // harder than it reads its answers, which is the shape of a client that has stopped
    // waiting and started spraying.
    std::size_t max_in_flight_per_connection = PEER_LIMIT_MAX_IN_FLIGHT_PER_CONNECTION;
};

// Per-peer and per-connection admission, checked before a call takes a worker slot.
//
// The address half is a token bucket per aggregated key, bounded by `max_keys`: an
// unbounded map keyed by something a peer chooses is how a limiter becomes the leak it
// was meant to prevent. When the map is full the least recently used key is dropped --
// a peer that comes back is charged as a new one, which errs towards letting it in.
//
// The connection half is a simple in-flight count with a cap, separate from the address
// bucket because the two answer different questions: the bucket asks "is this block
// sending too much", the cap asks "is this socket holding too many unanswered calls".
class PeerRateLimiter {
public:
    explicit PeerRateLimiter(PeerLimitOptions options = PeerLimitOptions{})
        : options_(normalize(options)) {}

    PeerRateLimiter(const PeerRateLimiter&) = delete;
    PeerRateLimiter& operator=(const PeerRateLimiter&) = delete;

    // True when the aggregated peer may start one more call.
    bool allow_peer(std::string_view peer, std::uint64_t now_ms) {
        const std::string key = peer_key(peer);
        if (key.empty()) {
            return true;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        auto stored = buckets_.find(key);
        if (!stored.has_value()) {
            if (buckets_.size() >= options_.max_keys) {
                evict_lru_locked();
            }
            stored = buckets_.insert(key, options_.rate_per_second, options_.burst);
        }
        buckets_.touch(*stored);
        // The node a handle names does not move when the table is reordered, so this reference
        // survives the touch above.
        if (!(*stored)->value.limiter.try_acquire(now_ms)) {
            ++rejected_peers_;
            return false;
        }
        return true;
    }

    // True when the connection may hold one more in-flight call. A connection id of 0
    // means the call did not arrive over a counted connection (a direct handler call in
    // a test, an in-process dispatch), and there is no window to charge.
    bool allow_connection(std::uint64_t connection_id) {
        if (connection_id == 0) {
            return true;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        std::size_t& in_flight = in_flight_[connection_id];
        if (in_flight >= options_.max_in_flight_per_connection) {
            ++rejected_connections_;
            return false;
        }
        ++in_flight;
        return true;
    }

    // Gives back the slot allow_connection() took. Called once per admitted call, in
    // every path, which is what keeps the cap from ratcheting shut after a refusal.
    void release_connection(std::uint64_t connection_id) {
        if (connection_id == 0) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const auto iterator = in_flight_.find(connection_id);
        if (iterator == in_flight_.end()) {
            return;
        }
        if (iterator->second > 1) {
            --iterator->second;
            return;
        }
        // Erased at zero, so a long tail of short-lived connections does not leave one
        // entry per socket the process has ever accepted.
        in_flight_.erase(iterator);
    }

    std::size_t in_flight(std::uint64_t connection_id) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto iterator = in_flight_.find(connection_id);
        return iterator == in_flight_.end() ? 0 : iterator->second;
    }

    std::size_t tracked_peers() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return buckets_.size();
    }

    std::uint64_t rejected_peers() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return rejected_peers_;
    }

    std::uint64_t rejected_connections() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return rejected_connections_;
    }

    const PeerLimitOptions& options() const noexcept { return options_; }

    // Publishes the two shed totals. Same shape as the identity limiter: the counters here are
    // absolute and the registry only takes deltas, so the last published values are kept and
    // two scrapes in a row report the same total instead of doubling it.
    //
    // `reason` is what separates the two, and they answer different questions: rate is "this
    // block is sending too much", in_flight is "this one socket is holding too many unanswered
    // calls". An operator looking at a single number could not tell a noisy neighbour from a
    // slow handler, which is the only reason the split is worth its cardinality.
    void publish_metrics(metrics::Registry& registry) {
        std::uint64_t peers = 0;
        std::uint64_t connections = 0;
        std::uint64_t peer_delta = 0;
        std::uint64_t connection_delta = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            peers = rejected_peers_;
            connections = rejected_connections_;
            peer_delta = peers - published_peers_;
            connection_delta = connections - published_connections_;
            published_peers_ = peers;
            published_connections_ = connections;
        }
        if (peer_delta != 0) {
            (void)registry.add_counter("tinyrpc_rpc_peer_shed_total",
                                       "Calls refused by the per peer shed",
                                       {{"reason", PEER_SHED_REASON_RATE}}, peer_delta);
        }
        if (connection_delta != 0) {
            (void)registry.add_counter("tinyrpc_rpc_peer_shed_total",
                                       "Calls refused by the per peer shed",
                                       {{"reason", PEER_SHED_REASON_IN_FLIGHT}}, connection_delta);
        }
    }

private:
    struct Bucket {
        Bucket(double rate, double burst) : limiter(rate, burst) {}
        TokenBucketRateLimiter limiter;
    };

    static PeerLimitOptions normalize(PeerLimitOptions options) {
        if (options.max_keys == 0) {
            options.max_keys = 1;
        }
        if (options.max_in_flight_per_connection == 0) {
            options.max_in_flight_per_connection = 1;
        }
        return options;
    }

    // One pop, not a walk: the table keeps recency order, so the coldest bucket is the tail of
    // a list. A peer that rotates addresses to keep this table full used to make every new
    // address pay for a scan of all of them, with the lock every call needs held.
    void evict_lru_locked() {
        const auto oldest = buckets_.coldest();
        if (oldest.has_value()) {
            buckets_.erase(*oldest);
        }
    }

    mutable std::mutex mutex_;
    PeerLimitOptions options_;
    util::internal::LruKeyTable<Bucket> buckets_;
    std::map<std::uint64_t, std::size_t> in_flight_;
    std::uint64_t rejected_peers_ = 0;
    std::uint64_t rejected_connections_ = 0;
    // Last values handed to a registry, so a scrape reports a delta and not a growing total.
    std::uint64_t published_peers_ = 0;
    std::uint64_t published_connections_ = 0;
};

}  // namespace tinyrpc::governance

#endif  // TINYRPC_GOVERNANCE_PEER_LIMITER_HPP
