#ifndef TINYRPC_GOVERNANCE_EDGE_POLICY_HPP
#define TINYRPC_GOVERNANCE_EDGE_POLICY_HPP

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/governance/peer_limiter.hpp"
#include "tinyrpc/governance/rate_limiter.hpp"
#include "tinyrpc/util/internal/lru_key_table.hpp"

namespace tinyrpc::governance {

// Milliseconds on the monotonic clock. The server paths need the same clock the token
// buckets already use, and they must not reach into the RPC layer for it: wall clock steps
// would hand a peer a fresh burst every time the machine's clock is corrected.
inline std::uint64_t edge_now_ms() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

struct EdgePolicyOptions {
    // Open connections one aggregated peer may hold. 0 disables the quota, which leaves the
    // server's global cap as the only bound -- that cap bounds the process, this bounds one
    // caller, and a caller is a block of addresses rather than a socket.
    std::size_t max_connections_per_peer = EDGE_MAX_CONNECTIONS_PER_PEER;
    // New connections one peer may open per second. 0 disables the accept rate: it is off by
    // default because the right value depends on how a deployment's clients reconnect, and a
    // guessed rate either does nothing or locks out a client that is merely restarting.
    double accept_rate_per_second = 0.0;
    // How many new connections may arrive at once. 0 means one second's worth of the rate.
    double accept_burst = 0.0;
    // Requests one connection may start per second. 0 disables the quota: the per-connection
    // input cap already bounds memory, and this bounds how often a client may ask.
    double requests_per_second = 0.0;
    // How many requests may arrive at once. 0 means one second's worth of the rate.
    double request_burst = 0.0;
    // Read progress: after its first byte a connection must average this many bytes per
    // second over `read_progress_grace_ms`. 0 disables the budget, which is the default
    // because a legitimate client may sit on a slow link and still be worth serving.
    std::uint32_t min_read_rate_bytes_per_second = 0;
    std::uint32_t read_progress_grace_ms = EDGE_READ_PROGRESS_GRACE_MS;
    // Bounded table. The key is chosen by the peer, so the map is bounded for the same reason
    // the peer limiter's is: an unbounded map keyed by something a peer picks is how a limiter
    // becomes the leak it was meant to prevent.
    std::size_t max_keys = EDGE_MAX_KEYS;
};

// One policy for every accept-and-read path, so HTTP/1, HTTP/2 and the native RPC listener do
// not grow three divergent answers to "is this caller too loud".
//
// It answers three questions the global connection cap cannot:
//   * connections: how many sockets one aggregated peer (a /24 or a /64, see peer_key) holds;
//   * requests: how fast one connection asks;
//   * progress: whether a connection that has started a request keeps sending it.
//
// The accounting is deliberately per connection id rather than per socket: the id is handed
// out by allocate_connection_id() and a released id must not be able to keep quota. Every
// method is safe to call from several reactors; the critical sections are map lookups and a
// few arithmetic operations.
class EdgePolicy {
public:
    explicit EdgePolicy(EdgePolicyOptions options = EdgePolicyOptions{})
        : options_(normalize(options)) {}

    EdgePolicy(const EdgePolicy&) = delete;
    EdgePolicy& operator=(const EdgePolicy&) = delete;

    // Master switch, so an operator can stop the refusals without rebuilding the object and
    // without dropping the connections already counted. While it is off nothing is admitted
    // or charged and nothing is judged slow; a release still gives back whatever an earlier
    // admit took, because a connection admitted before the switch must not keep quota forever.
    void set_enabled(bool enabled) {
        std::lock_guard<std::mutex> lock(mutex_);
        enabled_ = enabled;
    }

    bool enabled() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return enabled_;
    }

    // The id an admitted connection is counted under. It comes from here rather than from a
    // caller's own counter because one policy is shared by several accept points -- HTTP/1,
    // HTTP/2 and whatever a mux hands over -- and two servers numbering their sockets from one
    // would collide in the table below. A collision is read as "already charged": the second
    // peer gets its connection for free and its release pays off the first peer's debt.
    std::uint64_t allocate_connection_id() noexcept {
        return next_connection_id_.fetch_add(1, std::memory_order_relaxed);
    }

    // True when the peer may hold one more open connection.
    //
    // Idempotent per id: a connection admitted twice is charged once, so a caller that
    // re-checks on its way through cannot eat its own quota. An empty peer or an id of 0 is
    // not counted -- there is nothing to charge, and inventing a key would merge every
    // uncounted caller into one bucket.
    bool admit_connection(std::string_view peer, std::uint64_t connection_id,
                          std::uint64_t now_ms) {
        if (connection_id == 0) {
            return true;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_) {
            return true;
        }
        if (connections_.find(connection_id) != connections_.end()) {
            return true;
        }
        const std::string key = peer_key(peer);
        if (key.empty()) {
            return true;
        }
        const PeerTable::Handle stored = peer_state_locked(key);
        PeerState& state = stored->value;
        if (options_.max_connections_per_peer != 0 &&
            state.open >= options_.max_connections_per_peer) {
            ++rejected_connections_;
            return false;
        }
        if (options_.accept_rate_per_second > 0.0 && !state.accepts.try_acquire(now_ms)) {
            ++rejected_connections_;
            return false;
        }
        ++state.open;
        if (state.open == 1) {
            // Out of reach of eviction while it holds a socket: forgetting this count would let
            // a caller that is over quota buy itself back by making the table wrap around.
            peers_.pin(stored);
        }
        connections_.emplace(std::piecewise_construct, std::forward_as_tuple(connection_id),
                             std::forward_as_tuple(key, options_));
        ++open_connections_;
        return true;
    }

    // Gives back what admit_connection() charged. Called once per admitted connection, on
    // every path that ends it: a release that is skipped leaves the peer's quota ratcheting
    // shut and a second release of the same id is a no-op rather than a negative count.
    void release_connection(std::uint64_t connection_id) {
        if (connection_id == 0) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const auto iterator = connections_.find(connection_id);
        if (iterator == connections_.end()) {
            return;
        }
        const auto stored = peers_.find(iterator->second.key);
        if (stored.has_value() && (*stored)->value.open > 0) {
            --(*stored)->value.open;
            if ((*stored)->value.open == 0) {
                peers_.unpin(*stored);
            }
        }
        connections_.erase(iterator);
        --open_connections_;
    }

    // True when the connection may start one more request. A connection the policy never
    // admitted is not charged: an in-process dispatch has no socket to protect.
    bool admit_request(std::uint64_t connection_id, std::uint64_t now_ms) {
        if (connection_id == 0) {
            return true;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_) {
            return true;
        }
        if (options_.requests_per_second <= 0.0) {
            return true;
        }
        const auto iterator = connections_.find(connection_id);
        if (iterator == connections_.end()) {
            return true;
        }
        if (!iterator->second.requests.try_acquire(now_ms)) {
            ++rejected_requests_;
            return false;
        }
        return true;
    }

    // Ends the current read window and starts the next one at the caller's clock reading, so the
    // average is measured over one transfer rather than over the idle time that separated it from
    // the previous one. A keep-alive client that answers a reply and comes back a minute later
    // must not be judged on that minute: its cumulative average would be a handful of bytes per
    // second and the budget would close a connection that never misbehaved. The latch is left
    // alone -- a connection already judged slow is closed by whoever asked, and clearing the
    // verdict here would turn the budget into a suggestion.
    void restart_read_window(std::uint64_t connection_id, std::uint64_t now_ms) {
        if (connection_id == 0) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const auto iterator = connections_.find(connection_id);
        if (iterator == connections_.end()) {
            return;
        }
        ConnectionState& state = iterator->second;
        state.bytes_read = 0;
        state.first_read_ms = now_ms == 0 ? 1 : now_ms;
    }

    // Records bytes the connection has received. The first call starts the progress window;
    // the count is cumulative because the question is the average, not the last read.
    void note_read_progress(std::uint64_t connection_id, std::uint64_t bytes,
                            std::uint64_t now_ms) {
        if (connection_id == 0) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_) {
            return;
        }
        const auto iterator = connections_.find(connection_id);
        if (iterator == connections_.end()) {
            return;
        }
        if (iterator->second.first_read_ms == 0) {
            // The window starts at 1 rather than 0 so "no byte yet" and "first byte at the
            // clock's origin" cannot be confused for one another.
            iterator->second.first_read_ms = now_ms == 0 ? 1 : now_ms;
        }
        iterator->second.bytes_read += bytes;
    }

    // True when the connection has had its grace period and is still slower than the budget.
    //
    // The verdict is latched: once a connection is judged slow it stays slow, so a caller that
    // asks twice closes it once and a late burst of bytes does not buy it another window.
    bool read_progress_violated(std::uint64_t connection_id, std::uint64_t now_ms) {
        if (connection_id == 0) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_ || options_.min_read_rate_bytes_per_second == 0) {
            return false;
        }
        const auto iterator = connections_.find(connection_id);
        if (iterator == connections_.end()) {
            return false;
        }
        ConnectionState& state = iterator->second;
        if (state.slow) {
            return true;
        }
        if (state.first_read_ms == 0 || now_ms <= state.first_read_ms) {
            return false;
        }
        const std::uint64_t elapsed_ms = now_ms - state.first_read_ms;
        if (elapsed_ms < options_.read_progress_grace_ms) {
            return false;
        }
        const double rate =
            static_cast<double>(state.bytes_read) * 1000.0 / static_cast<double>(elapsed_ms);
        if (rate >= static_cast<double>(options_.min_read_rate_bytes_per_second)) {
            return false;
        }
        state.slow = true;
        ++slow_clients_closed_;
        return true;
    }

    // Adopted from the admin plane when an operator changes a limit at runtime. The buckets
    // keep their tokens, so a change of limit is a change of limit rather than a fresh burst
    // for everybody; the next refill clamps to the new ceiling.
    void update(EdgePolicyOptions options) {
        EdgePolicyOptions next = normalize(options);
        std::lock_guard<std::mutex> lock(mutex_);
        options_ = next;
        peers_.for_each([&next](auto& entry) {
            entry.value.accepts.set_rate_per_second(next.accept_rate_per_second);
            entry.value.accepts.set_burst_capacity(next.accept_burst);
        });
        for (auto& entry : connections_) {
            entry.second.requests.set_rate_per_second(next.requests_per_second);
            entry.second.requests.set_burst_capacity(next.request_burst);
        }
    }

    std::uint64_t rejected_connections() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return rejected_connections_;
    }

    std::uint64_t rejected_requests() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return rejected_requests_;
    }

    std::uint64_t slow_clients_closed() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return slow_clients_closed_;
    }

    std::size_t open_connections() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return open_connections_;
    }

    std::size_t tracked_peers() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return peers_.size();
    }

    const EdgePolicyOptions& options() const noexcept { return options_; }

private:
    struct PeerState {
        explicit PeerState(const EdgePolicyOptions& options)
            : accepts(options.accept_rate_per_second, options.accept_burst) {}

        std::size_t open = 0;
        TokenBucketRateLimiter accepts;
    };

    using PeerTable = util::internal::LruKeyTable<PeerState>;

    struct ConnectionState {
        ConnectionState(std::string peer_key_value, const EdgePolicyOptions& options)
            : key(std::move(peer_key_value)),
              requests(options.requests_per_second, options.request_burst) {}

        std::string key;
        TokenBucketRateLimiter requests;
        std::uint64_t bytes_read = 0;
        std::uint64_t first_read_ms = 0;
        bool slow = false;
    };

    static EdgePolicyOptions normalize(EdgePolicyOptions options) {
        if (options.max_keys == 0) {
            options.max_keys = 1;
        }
        if (options.accept_rate_per_second < 0.0) {
            options.accept_rate_per_second = 0.0;
        }
        if (options.requests_per_second < 0.0) {
            options.requests_per_second = 0.0;
        }
        if (options.accept_rate_per_second > 0.0 && options.accept_burst <= 0.0) {
            options.accept_burst = options.accept_rate_per_second;
        }
        if (options.requests_per_second > 0.0 && options.request_burst <= 0.0) {
            options.request_burst = options.requests_per_second;
        }
        if (options.min_read_rate_bytes_per_second != 0 && options.read_progress_grace_ms == 0) {
            options.read_progress_grace_ms = 1;
        }
        return options;
    }

    // The peer's counters together with its position in the recency order, because the caller
    // also decides whether that position is out of reach of eviction. Recording the use happens
    // here so a refused connection still counts as one, as before.
    PeerTable::Handle peer_state_locked(const std::string& key) {
        const auto found = peers_.find(key);
        if (found.has_value()) {
            peers_.touch(*found);
            return *found;
        }
        if (peers_.size() >= options_.max_keys) {
            evict_lru_locked();
        }
        return peers_.insert(key, options_);
    }

    // Drops the least recently seen peer that holds no open connection. A peer with sockets
    // still open is not a candidate, and the table keeps those out of the list this reads, so
    // the answer is the tail rather than a walk of every entry. Nothing to drop when every peer
    // is holding a socket: the table then sits above its ceiling until one of them is released,
    // which is the price of not forgetting an open count.
    void evict_lru_locked() {
        const auto oldest = peers_.coldest();
        if (oldest.has_value()) {
            peers_.erase(*oldest);
        }
    }

    mutable std::mutex mutex_;
    EdgePolicyOptions options_;
    // On by default: a policy is created to be enforced, and the deployment that does not want
    // one simply never installs it.
    bool enabled_ = true;
    // Never returns the id of an existing connection, whatever the calling server or reactor.
    std::atomic<std::uint64_t> next_connection_id_{1};
    PeerTable peers_;
    std::map<std::uint64_t, ConnectionState> connections_;
    std::uint64_t rejected_connections_ = 0;
    std::uint64_t rejected_requests_ = 0;
    std::uint64_t slow_clients_closed_ = 0;
    std::size_t open_connections_ = 0;
};

// One admitted socket, from the accept point to whatever finally closes it.
//
// It carries the policy instead of leaving each caller to remember which one admitted it, so a
// release always lands on the table the charge was taken from: two servers given different
// instances cannot pay each other's debt, and a handle dropped on any path -- a refused reactor
// registration, a handover that never happened, a shutdown sweep -- gives the quota back through
// its destructor. Move-only, because two owners of one charge would release it twice; moving
// leaves the source empty so a later close() there is a no-op rather than a second release.
class EdgeConnection {
public:
    EdgeConnection() = default;
    EdgeConnection(std::shared_ptr<EdgePolicy> policy, std::uint64_t id) noexcept
        : policy_(std::move(policy)), id_(id) {}

    EdgeConnection(const EdgeConnection&) = delete;
    EdgeConnection& operator=(const EdgeConnection&) = delete;

    EdgeConnection(EdgeConnection&& other) noexcept
        : policy_(std::move(other.policy_)), id_(other.id_) {
        other.id_ = 0;
    }

    EdgeConnection& operator=(EdgeConnection&& other) noexcept {
        if (this != &other) {
            release();
            policy_ = std::move(other.policy_);
            id_ = other.id_;
            other.id_ = 0;
        }
        return *this;
    }

    ~EdgeConnection() { release(); }

    // An admitted connection. A peer whose quota was full gets an empty handle, which is how
    // the accept points tell "refused" from "admitted but not counted": a server running
    // without a policy, or one admitted while the policy was switched off, holds an id that the
    // table does not know, and every method below treats that as nothing to charge.
    bool valid() const noexcept { return policy_ != nullptr && id_ != 0; }

    std::uint64_t id() const noexcept { return id_; }

    const std::shared_ptr<EdgePolicy>& policy() const noexcept { return policy_; }

    // Idempotent: the destructor releases too, and a close() that ran first must not leave a
    // second release for it to perform.
    void release() noexcept {
        if (policy_ != nullptr && id_ != 0) {
            policy_->release_connection(id_);
        }
        id_ = 0;
    }

    // True when the connection may start one more request.
    bool admit_request(std::uint64_t now_ms) {
        return !valid() || policy_->admit_request(id_, now_ms);
    }

    // The peer is between transfers, so the next bytes are judged on their own. Called by a
    // connection that is about to read the first byte of something new.
    void restart_read_window(std::uint64_t now_ms) {
        if (valid()) {
            policy_->restart_read_window(id_, now_ms);
        }
    }

    // Records what one read event brought and answers whether the connection has fallen behind
    // its read budget. One call for both halves: a caller that notes without judging spends the
    // work and never learns the verdict, and the two must read the clock once so they agree on
    // which window they are talking about.
    bool observe_read(std::uint64_t bytes, std::uint64_t now_ms) {
        if (!valid()) {
            return false;
        }
        policy_->note_read_progress(id_, bytes, now_ms);
        return policy_->read_progress_violated(id_, now_ms);
    }

private:
    std::shared_ptr<EdgePolicy> policy_;
    std::uint64_t id_ = 0;
};

// The idiom every accept path uses: take an id from the policy, ask, and come back with either
// an admitted connection or an empty handle. An empty handle means refused and the reason is
// already in the policy's counters; the caller closes the socket it still owns.
inline EdgeConnection admit_edge(const std::shared_ptr<EdgePolicy>& policy, std::string_view peer,
                                 std::uint64_t now_ms) {
    if (policy == nullptr) {
        return EdgeConnection{};
    }
    const std::uint64_t id = policy->allocate_connection_id();
    if (!policy->admit_connection(peer, id, now_ms)) {
        return EdgeConnection{};
    }
    return EdgeConnection{policy, id};
}

}  // namespace tinyrpc::governance

#endif  // TINYRPC_GOVERNANCE_EDGE_POLICY_HPP
