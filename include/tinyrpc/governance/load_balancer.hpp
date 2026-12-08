#ifndef TINYRPC_GOVERNANCE_LOAD_BALANCER_HPP
#define TINYRPC_GOVERNANCE_LOAD_BALANCER_HPP

#include <cstddef>
#include <cstdint>
#include <memory>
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

// A remote service node the client may call. Health state is updated by the
// caller after each attempt; the load balancer only reads it.
class BackendNode {
public:
    BackendNode(std::string name, std::string host, std::uint16_t port, std::uint32_t weight = 1)
        : name_(std::move(name)),
          host_(std::move(host)),
          port_(port),
          weight_(weight == 0 ? 1 : weight) {}

    const std::string& name() const noexcept { return name_; }
    const std::string& host() const noexcept { return host_; }
    std::uint16_t port() const noexcept { return port_; }
    std::uint32_t weight() const noexcept { return weight_; }

    std::uint32_t consecutive_failures() const noexcept { return consecutive_failures_; }
    bool isolated() const noexcept { return isolated_; }

    // Selectable again once the isolation window has elapsed; that attempt acts
    // as the probe and either restores the node or isolates it again.
    bool available(std::uint64_t now_ms) const noexcept {
        return !isolated_ || now_ms >= isolated_until_ms_;
    }

    void report_success() {
        consecutive_failures_ = 0;
        isolated_ = false;
        isolated_until_ms_ = 0;
    }

    void report_failure(std::uint64_t now_ms, const HealthPolicy& policy) {
        if (consecutive_failures_ < UINT32_MAX) {
            ++consecutive_failures_;
        }
        const std::uint32_t threshold =
            policy.failure_threshold == 0 ? 1 : policy.failure_threshold;
        if (consecutive_failures_ >= threshold) {
            isolated_ = true;
            isolated_until_ms_ = now_ms + policy.isolation_window_ms;
            TINYRPC_LOG_WARN("backend %s isolated after %u consecutive failures", name_.c_str(),
                             consecutive_failures_);
        }
    }

private:
    std::string name_;
    std::string host_;
    std::uint16_t port_ = 0;
    std::uint32_t weight_ = 1;
    std::uint32_t consecutive_failures_ = 0;
    bool isolated_ = false;
    std::uint64_t isolated_until_ms_ = 0;
};

// Strategy base class. select() returns a non-owning pointer into the pool;
// nodes stay alive until the balancer is destroyed.
class LoadBalancer {
public:
    explicit LoadBalancer(HealthPolicy policy = HealthPolicy{}) : policy_(policy) {}

    virtual ~LoadBalancer() = default;

    LoadBalancer(const LoadBalancer&) = delete;
    LoadBalancer& operator=(const LoadBalancer&) = delete;

    Expected<void> add_node(BackendNode node) {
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

    std::size_t node_count() const noexcept { return nodes_.size(); }

    const BackendNode* node_at(std::size_t index) const {
        return index < nodes_.size() ? nodes_[index].get() : nullptr;
    }

    BackendNode* node_at(std::size_t index) {
        return index < nodes_.size() ? nodes_[index].get() : nullptr;
    }

    std::size_t available_count(std::uint64_t now_ms) const {
        std::size_t count = 0;
        for (const auto& node : nodes_) {
            if (node->available(now_ms)) {
                ++count;
            }
        }
        return count;
    }

    Expected<BackendNode*> select(std::uint64_t now_ms) {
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
        const std::size_t index = pick(candidates, now_ms);
        return candidates[index % candidates.size()];
    }

    void report_failure(BackendNode& node, std::uint64_t now_ms) {
        node.report_failure(now_ms, policy_);
    }

    void report_success(BackendNode& node) { node.report_success(); }

    const HealthPolicy& policy() const noexcept { return policy_; }

    virtual std::string_view name() const noexcept = 0;

protected:
    virtual std::size_t pick(const std::vector<BackendNode*>& candidates, std::uint64_t now_ms) = 0;

private:
    HealthPolicy policy_;
    std::vector<std::unique_ptr<BackendNode>> nodes_;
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

}  // namespace tinyrpc::governance

#endif  // TINYRPC_GOVERNANCE_LOAD_BALANCER_HPP
