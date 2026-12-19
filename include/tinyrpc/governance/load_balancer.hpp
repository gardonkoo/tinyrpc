#ifndef TINYRPC_GOVERNANCE_LOAD_BALANCER_HPP
#define TINYRPC_GOVERNANCE_LOAD_BALANCER_HPP

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"

namespace tinyrpc::governance {

// Health thresholds are safe to tune at runtime (HTTP admin), so they live in a
// policy object instead of being hard coded.
struct HealthPolicy {
    std::uint32_t failure_threshold = CLIENT_FAILURE_THRESHOLD;
    std::uint32_t isolation_window_ms = CLIENT_ISOLATION_WINDOW_MS;
};

// A zone is where a replica runs: a rack, an availability zone, a region. Preferring the
// local one is what keeps a call from crossing a region when a neighbour could have taken
// it, and this is the only place in the framework that reads the distinction.
struct ZonePolicy {
    // The zone this client runs in. Empty means no preference, which is what a single-zone
    // deployment should leave it at.
    std::string local_zone;
    // Refuse to leave the zone when it has no healthy node. Off by default: a zone that
    // isolates itself is a worse failure than a call that crosses a boundary, and a caller
    // who would rather fail says so.
    bool strict = false;
};

// A remote service node the client may call. Health state is updated by the
// caller after each attempt; the load balancer only reads it.
//
// The state a call path writes and a selection reads -- failures, isolation, the load gauge,
// the latency average -- is atomic. The thread that reports a call is not the thread that picks
// the next node, and the report often runs after the call returned, on a thread that holds no
// lock at all; plain fields here would be a data race on every concurrent client, and under
// enough of them a node that reads as isolated to one thread and healthy to another.
class BackendNode {
public:
    BackendNode(std::string name, std::string host, std::uint16_t port, std::uint32_t weight = 1,
                std::string zone = {})
        : name_(std::move(name)),
          host_(std::move(host)),
          port_(port),
          weight_(weight == 0 ? 1 : weight),
          zone_(std::move(zone)) {}

    // A node is moved into the table when it is registered, so the move has to carry the
    // counters as they stand. An atomic is not movable, which is why this is written out: the
    // alternative is a copy that silently resets a node's health on the way in.
    BackendNode(BackendNode&& other) noexcept
        : name_(std::move(other.name_)),
          host_(std::move(other.host_)),
          port_(other.port_),
          weight_(other.weight_.load(std::memory_order_relaxed)),
          zone_(other.zone_copy()),
          consecutive_failures_(other.consecutive_failures_.load(std::memory_order_relaxed)),
          isolated_(other.isolated_.load(std::memory_order_relaxed)),
          draining_(other.draining_.load(std::memory_order_relaxed)),
          isolated_until_ms_(other.isolated_until_ms_.load(std::memory_order_relaxed)),
          ewma_latency_us_(other.ewma_latency_us_.load(std::memory_order_relaxed)),
          inflight_(other.inflight_.load(std::memory_order_relaxed)),
          last_attempt_ms_(other.last_attempt_ms_.load(std::memory_order_relaxed)) {}

    BackendNode& operator=(BackendNode&&) = delete;
    BackendNode(const BackendNode&) = delete;
    BackendNode& operator=(const BackendNode&) = delete;

    const std::string& name() const noexcept { return name_; }
    const std::string& host() const noexcept { return host_; }
    std::uint16_t port() const noexcept { return port_; }
    std::uint32_t weight() const noexcept { return weight_.load(std::memory_order_relaxed); }

    // Where this replica runs, as whoever registered it declared. Empty means unknown, and
    // an unknown zone is never the local one: a policy that assumed it would send every
    // call to the nodes that forgot to declare where they are.
    //
    // Returned by value rather than by reference: a registry may move a replica between zones
    // while a selection is reading it, and a reference would hand out the string a concurrent
    // set_zone() is rewriting.
    std::string zone() const {
        std::lock_guard<std::mutex> guard(zone_mutex_);
        return zone_;
    }

    std::uint32_t consecutive_failures() const noexcept {
        return consecutive_failures_.load(std::memory_order_relaxed);
    }

    bool isolated() const noexcept { return isolated_.load(std::memory_order_acquire); }

    // Selectable again once the isolation window has elapsed; that attempt acts
    // as the probe and either restores the node or isolates it again. A draining
    // node is never selectable: it was removed from the table, so new calls must
    // go elsewhere while the calls already holding it finish.
    bool available(std::uint64_t now_ms) const noexcept {
        if (draining_.load(std::memory_order_relaxed)) {
            return false;
        }
        return !isolated() || now_ms >= isolated_until_ms_.load(std::memory_order_relaxed);
    }

    // Called when discovery says this node is gone. It is a one-way switch: a node
    // that comes back is a new node with a new pool, not this one revived.
    void mark_draining() noexcept { draining_.store(true, std::memory_order_release); }

    bool draining() const noexcept { return draining_.load(std::memory_order_acquire); }

    // Weight is the one field a registry may change in place; host and port are not,
    // because a pool is bound to an address.
    void set_weight(std::uint32_t weight) noexcept {
        weight_.store(weight == 0 ? 1 : weight, std::memory_order_relaxed);
    }

    // A registry may move a replica between zones while the client runs, so the zone is
    // mutable for the same reason the weight is. The effect on a keyed strategy is
    // immediate, because the score folds the zone in -- which is the point of moving the
    // replica in the first place.
    void set_zone(std::string zone) {
        std::lock_guard<std::mutex> guard(zone_mutex_);
        zone_ = std::move(zone);
    }

    void report_success() noexcept {
        consecutive_failures_.store(0, std::memory_order_relaxed);
        isolated_.store(false, std::memory_order_release);
        isolated_until_ms_.store(0, std::memory_order_relaxed);
    }

    void report_failure(std::uint64_t now_ms, const HealthPolicy& policy) noexcept {
        // A read followed by a store would lose a failure reported by another thread in
        // between, and a node one failure short of the threshold would take that many extra
        // failures to isolate.
        std::uint32_t previous = consecutive_failures_.load(std::memory_order_relaxed);
        while (previous < UINT32_MAX &&
               !consecutive_failures_.compare_exchange_weak(
                   previous, previous + 1, std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
        const std::uint32_t failures = previous == UINT32_MAX ? UINT32_MAX : previous + 1;
        const std::uint32_t threshold =
            policy.failure_threshold == 0 ? 1 : policy.failure_threshold;
        if (failures >= threshold) {
            isolated_until_ms_.store(now_ms + policy.isolation_window_ms,
                                     std::memory_order_relaxed);
            isolated_.store(true, std::memory_order_release);
            TINYRPC_LOG_WARN("backend %s isolated after %u consecutive failures", name_.c_str(),
                             failures);
        }
    }

    // -----------------------------------------------------------------------
    // Load: what the client measured here, and how much of it is busy right now.
    // -----------------------------------------------------------------------

    // Exponentially weighted average of the call latency observed on this node, in
    // microseconds. Zero means nothing has been measured yet: a node the client has never
    // called is an unknown, not a fast one, and the strategies that read this treat it as
    // worth one exploratory call.
    std::uint64_t ewma_latency_us() const noexcept {
        return ewma_latency_us_.load(std::memory_order_relaxed);
    }

    // Calls this node was handed and that have not reported back yet.
    std::uint32_t inflight() const noexcept { return inflight_.load(std::memory_order_relaxed); }

    // One latency sample, blended with the configured decay. A sample is clamped rather than
    // rejected: a call that took a minute is a real observation, it just must not swamp the
    // average of a node whose other calls take a millisecond.
    void observe_latency(std::uint64_t latency_us) noexcept {
        const std::uint64_t sample =
            latency_us > CLIENT_MAX_LATENCY_SAMPLE_US ? CLIENT_MAX_LATENCY_SAMPLE_US : latency_us;
        const std::uint64_t decay =
            CLIENT_LATENCY_EWMA_DECAY_PERCENT > 100 ? 100 : CLIENT_LATENCY_EWMA_DECAY_PERCENT;
        std::uint64_t current = ewma_latency_us_.load(std::memory_order_relaxed);
        for (;;) {
            const std::uint64_t blended =
                current == 0 ? sample : (current * (100ULL - decay) + sample * decay) / 100ULL;
            if (ewma_latency_us_.compare_exchange_weak(current, blended, std::memory_order_relaxed,
                                                       std::memory_order_relaxed)) {
                return;
            }
        }
    }

    // The balancer counts an attempt when it hands the node out and closes it on the report,
    // so inflight is a gauge of calls in progress rather than a total.
    void begin_attempt(std::uint64_t now_ms) noexcept {
        std::uint32_t current = inflight_.load(std::memory_order_relaxed);
        while (current < UINT32_MAX &&
               !inflight_.compare_exchange_weak(current, current + 1, std::memory_order_relaxed,
                                                std::memory_order_relaxed)) {
        }
        last_attempt_ms_.store(now_ms, std::memory_order_relaxed);
    }

    void end_attempt() noexcept {
        // A decrement that never goes below zero: a report can arrive for a node whose count
        // was already written off by expire_attempts().
        std::uint32_t current = inflight_.load(std::memory_order_relaxed);
        while (current > 0 &&
               !inflight_.compare_exchange_weak(current, current - 1, std::memory_order_relaxed,
                                                std::memory_order_relaxed)) {
        }
    }

    // Writes off attempts a caller never reported, so a leaked count cannot make a healthy
    // node look permanently busy.
    void expire_attempts(std::uint64_t now_ms) noexcept {
        const std::uint64_t last = last_attempt_ms_.load(std::memory_order_relaxed);
        std::uint32_t current = inflight_.load(std::memory_order_relaxed);
        if (current != 0 && now_ms >= last && now_ms - last >= CLIENT_ATTEMPT_IDLE_RESET_MS) {
            while (current != 0 &&
                   !inflight_.compare_exchange_weak(current, 0, std::memory_order_relaxed,
                                                    std::memory_order_relaxed)) {
            }
        }
    }

private:
    // Moved-from state, under the same lock set_zone() takes: a move in flight is still a
    // concurrent read as far as the compiler knows.
    std::string zone_copy() const {
        std::lock_guard<std::mutex> guard(zone_mutex_);
        return zone_;
    }

    std::string name_;
    std::string host_;
    std::uint16_t port_ = 0;
    std::atomic<std::uint32_t> weight_;
    mutable std::mutex zone_mutex_;
    std::string zone_;
    std::atomic<std::uint32_t> consecutive_failures_{0};
    std::atomic<bool> isolated_{false};
    std::atomic<bool> draining_{false};
    std::atomic<std::uint64_t> isolated_until_ms_{0};
    std::atomic<std::uint64_t> ewma_latency_us_{0};
    std::atomic<std::uint32_t> inflight_{0};
    std::atomic<std::uint64_t> last_attempt_ms_{0};
};

// Strategy base class. select() returns a non-owning pointer into the pool;
// nodes stay alive until the balancer is destroyed.
//
// One lock guards the node table and the strategy state, because the two are read together:
// every thread that has no connection to reuse selects a node, and discovery adds, reweights and
// retires nodes from another thread while that happens. pick() is called with the lock held,
// which is what makes a strategy's own cursor, engine or accumulated weight safe to touch
// without a second lock and without a lock order that could invert.
//
// The lock is not recursive, so pick() must not call back into the balancer: select(), add_node(),
// retire() and node_at() from inside a strategy deadlock the thread that is already holding it.
// A strategy reads the candidates it is handed and nothing else.
//
// Reporting goes the other way and takes no lock at all: report_success(), report_failure() and
// report_latency() only move the node's atomics, so the thread finishing a call can report while
// another thread is picking the next node.
class LoadBalancer {
public:
    explicit LoadBalancer(HealthPolicy policy = HealthPolicy{}) : policy_(policy) {}

    virtual ~LoadBalancer() = default;

    LoadBalancer(const LoadBalancer&) = delete;
    LoadBalancer& operator=(const LoadBalancer&) = delete;

    Expected<void> add_node(BackendNode node) {
        std::lock_guard<std::mutex> guard(table_mutex_);
        if (nodes_.size() >= CLIENT_MAX_BACKEND_NODE_COUNT) {
            TINYRPC_LOG_ERROR("backend node count exceeds %zu", CLIENT_MAX_BACKEND_NODE_COUNT);
            return ErrorCode::LIMIT_EXCEEDED;
        }
        nodes_.push_back(std::make_unique<BackendNode>(std::move(node)));
        TINYRPC_LOG_INFO("registered backend %s (%s:%u, weight=%u)", nodes_.back()->name().c_str(),
                         nodes_.back()->host().c_str(), nodes_.back()->port(),
                         nodes_.back()->weight());
        return make_ok();
    }

    std::size_t node_count() const noexcept {
        std::lock_guard<std::mutex> guard(table_mutex_);
        return nodes_.size();
    }

    // The pointer stays valid for the life of the balancer -- a retired node is moved aside, not
    // freed -- so a caller that got it here may keep it across later table changes.
    const BackendNode* node_at(std::size_t index) const {
        std::lock_guard<std::mutex> guard(table_mutex_);
        return index < nodes_.size() ? nodes_[index].get() : nullptr;
    }

    BackendNode* node_at(std::size_t index) {
        std::lock_guard<std::mutex> guard(table_mutex_);
        return index < nodes_.size() ? nodes_[index].get() : nullptr;
    }

    std::size_t available_count(std::uint64_t now_ms) const {
        std::lock_guard<std::mutex> guard(table_mutex_);
        std::size_t count = 0;
        for (const auto& node : nodes_) {
            if (node->available(now_ms)) {
                ++count;
            }
        }
        return count;
    }

    Expected<BackendNode*> select(std::uint64_t now_ms) {
        return select(now_ms, std::string_view{});
    }

    // Keyed selection. A strategy that places a key deterministically uses it (see
    // ConsistentHashLoadBalancer); the others ignore it, so carrying one is never an error.
    // A retry of one call must carry the same key, or the retry may land on a node the first
    // attempt never touched.
    //
    // The zone preference is applied here rather than inside a strategy, because where a
    // node is and how a node is chosen are different questions: every strategy answers the
    // second one about the candidates this leaves it.
    Expected<BackendNode*> select(std::uint64_t now_ms, std::string_view key) {
        std::lock_guard<std::mutex> guard(table_mutex_);
        std::vector<BackendNode*> candidates;
        candidates.reserve(nodes_.size());
        for (auto& node : nodes_) {
            if (node->available(now_ms)) {
                candidates.push_back(node.get());
            }
        }
        if (candidates.empty()) {
            TINYRPC_LOG_WARN("no healthy backend node among %zu", nodes_.size());
            return ErrorCode::NO_AVAILABLE_BACKEND;
        }
        if (!zone_policy_.local_zone.empty()) {
            std::vector<BackendNode*> local;
            local.reserve(candidates.size());
            for (BackendNode* candidate : candidates) {
                if (candidate->zone() == zone_policy_.local_zone) {
                    local.push_back(candidate);
                }
            }
            if (!local.empty()) {
                candidates.swap(local);
            } else if (zone_policy_.strict) {
                TINYRPC_LOG_WARN("no healthy backend in zone %s and crossing zones is off",
                                 zone_policy_.local_zone.c_str());
                return ErrorCode::NO_AVAILABLE_BACKEND;
            }
        }
        const std::size_t index = pick_with_key(candidates, now_ms, key);
        return candidates[index % candidates.size()];
    }

    // Both reports close the attempt the strategy opened when it handed the node out; a strategy
    // that does not count attempts leaves the gauge at zero and this is a no-op.
    void report_failure(BackendNode& node, std::uint64_t now_ms) {
        node.end_attempt();
        node.report_failure(now_ms, policy_);
    }

    void report_success(BackendNode& node) {
        node.end_attempt();
        node.report_success();
    }

    // Closes an attempt without a verdict. A call that was refused after the node was chosen --
    // an open breaker, a full local pool, a request the peer found unacceptable -- says nothing
    // about that node's health, but the count the selection opened still has to be closed, or the
    // node looks busy to the strategies that place by load for as long as the count is wrong.
    void report_abandoned(BackendNode& node) noexcept { node.end_attempt(); }

    // One latency sample for a node, taken by whoever timed the call. Kept separate from
    // report_success() because success and speed are different observations: a call can fail
    // slowly or succeed slowly, and the average is about how long the node takes.
    void report_latency(BackendNode& node, std::uint64_t latency_us) {
        node.observe_latency(latency_us);
    }

    // Takes a draining node out of the selectable set without freeing it. Tables published
    // before this call still point at the node, and a reader that loaded one keeps it
    // alive until the next publish, so freeing it here would be a use-after-free waiting
    // for a reload. Retired nodes are kept until the balancer dies.
    void retire(BackendNode* node) {
        std::lock_guard<std::mutex> guard(table_mutex_);
        for (auto iterator = nodes_.begin(); iterator != nodes_.end(); ++iterator) {
            if (iterator->get() == node) {
                node->mark_draining();
                retired_nodes_.push_back(std::move(*iterator));
                nodes_.erase(iterator);
                return;
            }
        }
    }

    const HealthPolicy& policy() const noexcept { return policy_; }

    // Where this client prefers to call. Set before the first select(), like the node table,
    // and read by every strategy.
    void set_zone_policy(ZonePolicy policy) {
        std::lock_guard<std::mutex> guard(table_mutex_);
        zone_policy_ = std::move(policy);
    }

    ZonePolicy zone_policy() const {
        std::lock_guard<std::mutex> guard(table_mutex_);
        return zone_policy_;
    }

    virtual std::string_view name() const noexcept = 0;

protected:
    virtual std::size_t pick(const std::vector<BackendNode*>& candidates, std::uint64_t now_ms) = 0;

    // The keyed variant. The default ignores the key, so a strategy that has nothing to do
    // with placement behaves exactly as it did before one arrived.
    virtual std::size_t pick_with_key(const std::vector<BackendNode*>& candidates,
                                      std::uint64_t now_ms, std::string_view /*key*/) {
        return pick(candidates, now_ms);
    }

private:
    HealthPolicy policy_;
    // Guards the table, the zone policy and -- because pick() runs under it -- every strategy's
    // own state.
    mutable std::mutex table_mutex_;
    ZonePolicy zone_policy_;
    std::vector<std::unique_ptr<BackendNode>> nodes_;
    // Nodes discovery removed. Kept alive because published pool tables and the pools
    // themselves still name them.
    std::vector<std::unique_ptr<BackendNode>> retired_nodes_;
};

// The attempt a selection opened, closed exactly once on every way out of a call.
//
// select() hands a node out and, for the strategies that place by load, opens an attempt on it.
// The call that received the node then has many ways to end -- success, a backend failure, a
// refusal that says nothing about the node, a stream the caller abandons -- and each of them used
// to have to remember to close the count, which is how a node ends up looking busy forever after a
// request that never reached it. A guard makes that structural instead: it is built from the
// selection, moved into whatever owns the call (a stream handle outlives the call that opened it),
// and closes the count when it settles or dies.
class AttemptGuard {
public:
    AttemptGuard() noexcept = default;

    AttemptGuard(LoadBalancer* balancer, BackendNode* node) noexcept
        : balancer_(balancer), node_(node) {}

    AttemptGuard(AttemptGuard&& other) noexcept : balancer_(other.balancer_), node_(other.node_) {
        other.forget();
    }

    AttemptGuard& operator=(AttemptGuard&& other) noexcept {
        if (this != &other) {
            abandon();
            balancer_ = other.balancer_;
            node_ = other.node_;
            other.forget();
        }
        return *this;
    }

    AttemptGuard(const AttemptGuard&) = delete;
    AttemptGuard& operator=(const AttemptGuard&) = delete;

    // An attempt nobody settled is closed without a verdict: the count returns and the node's
    // health is left exactly as it was.
    ~AttemptGuard() { abandon(); }

    bool active() const noexcept { return node_ != nullptr; }

    const BackendNode* node() const noexcept { return node_; }

    // The call reached the node and came back: the count and the health both move.
    void succeed() {
        if (balancer_ != nullptr && node_ != nullptr) {
            balancer_->report_success(*node_);
        }
        forget();
    }

    // The attempt failed in a way that says something about the node.
    void fail(std::uint64_t now_ms) {
        if (balancer_ != nullptr && node_ != nullptr) {
            balancer_->report_failure(*node_, now_ms);
        }
        forget();
    }

    // The attempt is over and told us nothing about the node.
    void abandon() noexcept {
        if (balancer_ != nullptr && node_ != nullptr) {
            balancer_->report_abandoned(*node_);
        }
        forget();
    }

private:
    void forget() noexcept {
        balancer_ = nullptr;
        node_ = nullptr;
    }

    LoadBalancer* balancer_ = nullptr;
    BackendNode* node_ = nullptr;
};

// Simple round robin over the currently selectable nodes.
class RoundRobinLoadBalancer : public LoadBalancer {
public:
    using LoadBalancer::LoadBalancer;

    std::string_view name() const noexcept override { return "round_robin"; }

protected:
    std::size_t pick(const std::vector<BackendNode*>& candidates,
                     std::uint64_t /*now_ms*/) override {
        const std::size_t index = static_cast<std::size_t>(cursor_++ % candidates.size());
        return index;
    }

private:
    std::uint64_t cursor_ = 0;
};

// Uniform random choice; the seed is injectable so tests stay deterministic.
class RandomLoadBalancer : public LoadBalancer {
public:
    explicit RandomLoadBalancer(std::uint32_t seed = std::random_device{}(),
                                HealthPolicy policy = HealthPolicy{})
        : LoadBalancer(policy), engine_(seed) {}

    std::string_view name() const noexcept override { return "random"; }

protected:
    std::size_t pick(const std::vector<BackendNode*>& candidates,
                     std::uint64_t /*now_ms*/) override {
        std::uniform_int_distribution<std::size_t> distribution(0, candidates.size() - 1);
        return distribution(engine_);
    }

private:
    std::mt19937 engine_;
};

// Smooth weighted round robin: weights are spread across selections instead of
// being bursty, and unhealthy nodes contribute no weight at all.
class WeightedRoundRobinLoadBalancer : public LoadBalancer {
public:
    using LoadBalancer::LoadBalancer;

    std::string_view name() const noexcept override { return "weighted_round_robin"; }

protected:
    std::size_t pick(const std::vector<BackendNode*>& candidates,
                     std::uint64_t /*now_ms*/) override {
        std::int64_t total = 0;
        std::size_t best = 0;
        std::int64_t best_current = 0;
        for (std::size_t index = 0; index < candidates.size(); ++index) {
            auto& current = current_[candidates[index]];
            current += static_cast<std::int64_t>(candidates[index]->weight());
            total += static_cast<std::int64_t>(candidates[index]->weight());
            if (current > best_current) {
                best_current = current;
                best = index;
            }
        }
        current_[candidates[best]] -= total;
        return best;
    }

private:
    std::unordered_map<const BackendNode*, std::int64_t> current_;
};

// Power of two choices over the latency the client measured: two candidates are drawn at
// random and the better one wins. The score is the average latency multiplied by the calls
// already in flight, so a fast node that already has a queue loses to a slower one that is
// free.
//
// Two random choices instead of one best node is what keeps the strategy from stampeding: an
// unmeasured node looks fast, every client picks it, and a "least loaded" balancer would send
// them all there; picking between two bounds how far the herd can move at once.
class P2CLoadBalancer : public LoadBalancer {
public:
    explicit P2CLoadBalancer(std::uint32_t seed = std::random_device{}(),
                             HealthPolicy policy = HealthPolicy{})
        : LoadBalancer(policy), engine_(seed) {}

    std::string_view name() const noexcept override { return "p2c_ewma"; }

protected:
    std::size_t pick(const std::vector<BackendNode*>& candidates, std::uint64_t now_ms) override {
        for (BackendNode* candidate : candidates) {
            candidate->expire_attempts(now_ms);
        }
        std::size_t chosen = 0;
        if (candidates.size() > 1) {
            std::uniform_int_distribution<std::size_t> distribution(0, candidates.size() - 1);
            const std::size_t first = distribution(engine_);
            std::size_t second = distribution(engine_);
            if (second == first) {
                second = (second + 1) % candidates.size();
            }
            chosen = better(candidates[first], candidates[second], first, second);
        }
        candidates[chosen]->begin_attempt(now_ms);
        return chosen;
    }

private:
    // A node with no measurement yet scores as one microsecond: it is worth trying, and the
    // in-flight multiplier still keeps a crowd from arriving at once.
    static std::uint64_t score(const BackendNode* node) noexcept {
        const std::uint64_t latency = node->ewma_latency_us() == 0 ? 1 : node->ewma_latency_us();
        return latency * (static_cast<std::uint64_t>(node->inflight()) + 1);
    }

    // Ties go to fewer calls in flight, then to the lower average. A complete tie keeps the first
    // draw rather than the lower index: breaking it by index would send every call to the first
    // node whenever two nodes are equally good, which is the one case round robin would have
    // handled better.
    static std::size_t better(const BackendNode* first, const BackendNode* second,
                              std::size_t first_index, std::size_t second_index) noexcept {
        const std::uint64_t first_score = score(first);
        const std::uint64_t second_score = score(second);
        if (first_score != second_score) {
            return first_score < second_score ? first_index : second_index;
        }
        if (first->inflight() != second->inflight()) {
            return first->inflight() < second->inflight() ? first_index : second_index;
        }
        if (first->ewma_latency_us() != second->ewma_latency_us()) {
            return first->ewma_latency_us() < second->ewma_latency_us() ? first_index
                                                                        : second_index;
        }
        return first_index;
    }

    std::mt19937 engine_;
};

// Rendezvous (highest random weight) hashing: the key is scored against every candidate and
// the highest score wins. No ring is built and no virtual-node count is configured, and the
// property that matters holds anyway: a node that leaves moves only the keys it owned, so a
// cache behind this keeps its hit rate when the pool changes size.
//
// The score is weighted, so a node with twice the weight takes about twice the keys. That
// ratio comes out of continuous arithmetic (-weight / ln(u)), which is why the score is a
// double: one build has to hash a node set consistently, not agree with another build on
// another architecture.
class ConsistentHashLoadBalancer : public LoadBalancer {
public:
    using LoadBalancer::LoadBalancer;

    std::string_view name() const noexcept override { return "consistent_hash"; }

protected:
    // A call that carries no routing key has nothing to place. Spreading those across the
    // candidates is the only honest answer: sending every keyless call to whoever wins the
    // empty key would be a preference nobody expressed.
    std::size_t pick(const std::vector<BackendNode*>& candidates,
                     std::uint64_t /*now_ms*/) override {
        const std::size_t index = static_cast<std::size_t>(cursor_++ % candidates.size());
        return index;
    }

    std::size_t pick_with_key(const std::vector<BackendNode*>& candidates, std::uint64_t now_ms,
                              std::string_view key) override {
        if (key.empty()) {
            return pick(candidates, now_ms);
        }
        std::size_t best = 0;
        double best_score = -1.0;
        for (std::size_t index = 0; index < candidates.size(); ++index) {
            const double score = rendezvous_score(*candidates[index], key);
            if (score > best_score) {
                best_score = score;
                best = index;
            }
        }
        return best;
    }

private:
    static std::uint64_t mix(std::uint64_t value) noexcept {
        value ^= value >> 30U;
        value *= 0xBF58476D1CE4E5B9ULL;
        value ^= value >> 27U;
        value *= 0x94D049BB133111EBULL;
        value ^= value >> 31U;
        return value;
    }

    // FNV-1a over one string, seeded with what was hashed before it, so a score is a
    // function of the key and the node's identity in one pass.
    static std::uint64_t fold(std::uint64_t hash, std::string_view text) noexcept {
        for (const char character : text) {
            hash ^= static_cast<unsigned char>(character);
            hash *= 1099511628211ULL;
        }
        return hash;
    }

    static double rendezvous_score(const BackendNode& node, std::string_view key) noexcept {
        std::uint64_t hash = fold(1469598103934665603ULL, key);
        hash = fold(hash, node.name());
        hash = fold(hash, node.zone());
        // A uniform draw in (0, 1): 53 bits is what a double holds, and the +1 keeps the
        // logarithm away from zero.
        const double draw =
            (static_cast<double>(mix(hash) >> 11U) + 1.0) * (1.0 / 9007199254740992.0);
        const double weight = static_cast<double>(node.weight() == 0 ? 1 : node.weight());
        return -weight / std::log(draw);
    }

    std::uint64_t cursor_ = 0;
};

}  // namespace tinyrpc::governance

#endif  // TINYRPC_GOVERNANCE_LOAD_BALANCER_HPP
