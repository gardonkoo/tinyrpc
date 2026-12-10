#ifndef TINYRPC_RPC_RPC_CLIENT_HPP
#define TINYRPC_RPC_RPC_CLIENT_HPP

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/governance/circuit_breaker.hpp"
#include "tinyrpc/governance/load_balancer.hpp"
#include "tinyrpc/governance/rate_limiter.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/rpc/connection_pool.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::rpc {

// Strategy the facade builds for itself. All three share the same health
// isolation and failure feedback; only the choice of a healthy node differs.
// Anything outside this list can be supplied through set_balancer().
enum class LoadBalanceStrategy : std::uint8_t {
    RoundRobin,
    Random,
    WeightedRoundRobin,
};

// Composition knobs for RpcClient. Plain aggregate so a caller can brace
// initialize it and only name what it cares about.
struct RpcClientOptions {
    governance::HealthPolicy health{};
    governance::CircuitBreaker::Options breaker{};
    // Both must be positive for the limiter to run; either being zero disables
    // it, which is the cheap default for a client that is not rate shaped.
    double rate_per_second = 0.0;
    double burst_capacity = 0.0;
    ConnectionPoolOptions pool{};
    LoadBalanceStrategy strategy = LoadBalanceStrategy::RoundRobin;
    // Seed for the random strategy; ignored by the others.
    std::uint32_t random_seed = 0;
    // Optional process wide channel ceiling, shared with the other pools of the
    // same process.
    std::shared_ptr<ConnectionBudget> budget;
};

// Client side facade that composes the governance components the framework
// already ships into one call path:
//
//   rate limiter -> load balancer -> per node channel pool -> circuit breaker
//                 -> RpcChannel::call -> report success/failure
//
// The pieces exist as standalone headers; without this class every caller has
// to re-derive the ordering and the feedback loops. A call is rejected fast with
// OVERLOADED when the bucket is dry, CIRCUIT_OPEN when the breaker is open, or
// NO_AVAILABLE_BACKEND when every node is isolated, and the chosen node's health
// is updated from the real outcome, so isolation and recovery actually happen.
//
// The breaker is consulted after a lease has been taken on purpose. A half-open
// breaker hands its single probe to the next caller, and a caller that then
// failed before touching the backend would keep that probe in flight forever;
// taking the lease first keeps the probe attached to a real attempt.
//
// The facade owns one ConnectionPool per backend node. The node pointers handed
// out by LoadBalancer::select() stay valid for the lifetime of the facade, and
// the node to pool mapping is published as an immutable table, so the call path
// takes no lock to find it.
class RpcClient {
public:
    using Clock = std::chrono::steady_clock;
    using BackendNode = governance::BackendNode;
    using CircuitBreaker = governance::CircuitBreaker;
    using LoadBalancer = governance::LoadBalancer;
    using Options = RpcClientOptions;
    using TokenBucketRateLimiter = governance::TokenBucketRateLimiter;

    explicit RpcClient(Options options = Options{})
        : options_(std::move(options)),
          balancer_(make_balancer(options_)),
          breaker_(options_.breaker),
          limiter_(options_.rate_per_second, options_.burst_capacity),
          limiter_enabled_(options_.rate_per_second > 0.0 && options_.burst_capacity > 0.0) {}

    RpcClient(const RpcClient&) = delete;
    RpcClient& operator=(const RpcClient&) = delete;

    // Registers a backend and creates its channel pool. The name is used for
    // logging only; host must be a numeric IPv4 endpoint, as RpcChannel requires.
    Expected<void> add_node(std::string name, std::string host, std::uint16_t port,
                            std::uint32_t weight = 1) {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::size_t index = balancer_->node_count();
        const Expected<void> added =
            balancer_->add_node(BackendNode(std::move(name), std::move(host), port, weight));
        if (!added) {
            return added;
        }
        const BackendNode* node = balancer_->node_at(index);
        if (node == nullptr) {
            return ErrorCode::INTERNAL_ERROR;
        }
        auto pool = std::make_unique<ConnectionPool>(node->host(), node->port(), options_.pool);
        if (options_.budget != nullptr && !pool->set_budget(options_.budget)) {
            TINYRPC_LOG_WARN("node %s starts without a connection budget", node->name().c_str());
        }
        pools_.push_back(std::move(pool));
        publish_table_locked();
        return make_ok();
    }

    // Replaces the built-in strategy. Only valid before the first add_node(),
    // because the balancer owns the node objects the pool table points at.
    Expected<void> set_balancer(std::unique_ptr<LoadBalancer> balancer) {
        if (balancer == nullptr) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (!pools_.empty()) {
            TINYRPC_LOG_ERROR("the load balancer cannot be replaced after a node was added");
            return ErrorCode::INVALID_ARGUMENT;
        }
        balancer_ = std::move(balancer);
        return make_ok();
    }

    // Issues one unary call through the whole governance chain.
    Expected<Buffer> call(std::string_view service, std::string_view method, BufferView request,
                          std::uint32_t timeout_ms = 0) {
        const std::uint64_t now_ms = now_millis();

        if (limiter_enabled_ && !limiter_.try_acquire(now_ms)) {
            return ErrorCode::OVERLOADED;
        }

        const Expected<BackendNode*> selected = balancer_->select(now_ms);
        if (!selected) {
            return selected.error();
        }
        BackendNode* node = selected.value();

        ConnectionPool* pool = find_pool(node);
        if (pool == nullptr) {
            TINYRPC_LOG_ERROR("backend %s has no channel pool", node->name().c_str());
            return ErrorCode::INTERNAL_ERROR;
        }

        Expected<ConnectionLease> lease = pool->acquire(now_ms);
        if (!lease) {
            // Local capacity, not backend health: shed the node so traffic can
            // spread to its peers, but leave the shared breaker alone.
            balancer_->report_failure(*node, now_ms);
            return lease.error();
        }

        if (!breaker_.allow(now_ms)) {
            return ErrorCode::CIRCUIT_OPEN;
        }

        const Expected<Buffer> response = lease->call(service, method, request, timeout_ms);
        if (response) {
            balancer_->report_success(*node);
            breaker_.on_success();
            return response;
        }

        // A rejected request or a missing service/method says nothing about the
        // node's health, so only backend failures feed the balancer and breaker.
        if (is_backend_failure(response.error())) {
            balancer_->report_failure(*node, now_ms);
            breaker_.on_failure(now_ms);
        }
        return response;
    }

    LoadBalancer& balancer() noexcept { return *balancer_; }

    const LoadBalancer& balancer() const noexcept { return *balancer_; }

    CircuitBreaker& breaker() noexcept { return breaker_; }

    TokenBucketRateLimiter& limiter() noexcept { return limiter_; }

    std::size_t node_count() const noexcept { return balancer_->node_count(); }

    static std::uint64_t now_millis() noexcept {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch())
                .count());
    }

private:
    struct PoolSlot {
        const BackendNode* node = nullptr;
        ConnectionPool* pool = nullptr;
    };

    // Immutable snapshot of the node to pool mapping. Published once per
    // add_node() and never mutated afterwards, so readers need no lock.
    struct PoolTable {
        std::vector<PoolSlot> slots;
    };

    // Failures that indicate the backend is unhealthy rather than the request
    // being bad. Only these isolate a node or move the breaker.
    static bool is_backend_failure(ErrorCode error) noexcept {
        switch (error) {
            case ErrorCode::SOCKET_ERROR:
            case ErrorCode::CONNECTION_CLOSED:
            case ErrorCode::CONNECTION_TIMEOUT:
            case ErrorCode::IO_ERROR:
            case ErrorCode::DEADLINE_EXCEEDED:
            case ErrorCode::OVERLOADED:
            case ErrorCode::RESOURCE_EXHAUSTED:
            case ErrorCode::INTERNAL_ERROR:
                return true;
            default:
                return false;
        }
    }

    ConnectionPool* find_pool(const BackendNode* node) const noexcept {
        const PoolTable* table = table_.load(std::memory_order_acquire);
        if (table == nullptr) {
            return nullptr;
        }
        for (const PoolSlot& slot : table->slots) {
            if (slot.node == node) {
                return slot.pool;
            }
        }
        return nullptr;
    }

    // Rebuilds and publishes the mapping. The caller holds mutex_; superseded
    // tables are kept alive so a reader that loaded one last can finish with it.
    void publish_table_locked() {
        auto table = std::make_unique<PoolTable>();
        table->slots.reserve(pools_.size());
        for (std::size_t index = 0; index < pools_.size(); ++index) {
            table->slots.push_back(PoolSlot{balancer_->node_at(index), pools_[index].get()});
        }
        const PoolTable* published = table.get();
        retired_.push_back(std::move(table));
        table_.store(published, std::memory_order_release);
    }

    // Builds the strategy named in the options. Health isolation is shared by
    // every strategy because they all derive from LoadBalancer.
    static std::unique_ptr<LoadBalancer> make_balancer(const Options& options) {
        switch (options.strategy) {
            case LoadBalanceStrategy::Random:
                return std::make_unique<governance::RandomLoadBalancer>(options.random_seed,
                                                                        options.health);
            case LoadBalanceStrategy::WeightedRoundRobin:
                return std::make_unique<governance::WeightedRoundRobinLoadBalancer>(options.health);
            case LoadBalanceStrategy::RoundRobin:
            default:
                return std::make_unique<governance::RoundRobinLoadBalancer>(options.health);
        }
    }

    Options options_;
    // Owned through the base pointer so the strategy is a runtime choice, not a
    // fixed type baked into the facade.
    std::unique_ptr<LoadBalancer> balancer_;
    CircuitBreaker breaker_;
    TokenBucketRateLimiter limiter_;
    bool limiter_enabled_ = false;

    mutable std::mutex mutex_;
    std::vector<std::unique_ptr<ConnectionPool>> pools_;
    std::vector<std::unique_ptr<PoolTable>> retired_;
    std::atomic<const PoolTable*> table_{nullptr};
};

}  // namespace tinyrpc::rpc

#endif  // TINYRPC_RPC_RPC_CLIENT_HPP
