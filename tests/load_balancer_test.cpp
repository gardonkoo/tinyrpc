#include "tinyrpc/governance/load_balancer.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>

#include <gtest/gtest.h>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"

namespace {

using tinyrpc::CLIENT_ATTEMPT_IDLE_RESET_MS;
using tinyrpc::ErrorCode;
using tinyrpc::governance::BackendNode;
using tinyrpc::governance::HealthPolicy;
using tinyrpc::governance::P2CLoadBalancer;
using tinyrpc::governance::RandomLoadBalancer;
using tinyrpc::governance::RoundRobinLoadBalancer;
using tinyrpc::governance::WeightedRoundRobinLoadBalancer;

BackendNode make_node(const std::string& name, std::uint32_t weight = 1) {
    return BackendNode(name, "127.0.0.1", 9000, weight);
}

TEST(LoadBalancerTest, RoundRobinCyclesThroughNodes) {
    RoundRobinLoadBalancer balancer;
    ASSERT_TRUE(balancer.add_node(make_node("a")).has_value());
    ASSERT_TRUE(balancer.add_node(make_node("b")).has_value());
    ASSERT_TRUE(balancer.add_node(make_node("c")).has_value());
    EXPECT_EQ(balancer.name(), "round_robin");

    EXPECT_EQ(balancer.select(0).value()->name(), "a");
    EXPECT_EQ(balancer.select(0).value()->name(), "b");
    EXPECT_EQ(balancer.select(0).value()->name(), "c");
    EXPECT_EQ(balancer.select(0).value()->name(), "a");
    EXPECT_EQ(balancer.available_count(0), 3U);
}

TEST(LoadBalancerTest, IsolatesAfterThresholdAndRecovers) {
    RoundRobinLoadBalancer balancer(HealthPolicy{2, 1000});
    ASSERT_TRUE(balancer.add_node(make_node("a")).has_value());
    ASSERT_TRUE(balancer.add_node(make_node("b")).has_value());

    BackendNode* first = balancer.select(0).value();
    ASSERT_EQ(first->name(), "a");
    balancer.report_failure(*first, 10);
    EXPECT_FALSE(first->isolated());
    balancer.report_failure(*first, 20);
    EXPECT_TRUE(first->isolated());
    EXPECT_EQ(first->consecutive_failures(), 2U);
    EXPECT_FALSE(first->available(500));

    // Only the healthy node is selected while the isolation window is open.
    for (int attempt = 0; attempt < 4; ++attempt) {
        EXPECT_EQ(balancer.select(500).value()->name(), "b");
    }

    // Window elapsed: the node is selectable again and a success restores it.
    EXPECT_TRUE(first->available(1020));
    BackendNode* recovered = nullptr;
    for (int attempt = 0; attempt < 3; ++attempt) {
        auto selected = balancer.select(1500);
        ASSERT_TRUE(selected.has_value());
        if (selected.value()->name() == "a") {
            recovered = selected.value();
        }
    }
    ASSERT_NE(recovered, nullptr);
    balancer.report_success(*recovered);
    EXPECT_FALSE(recovered->isolated());
    EXPECT_EQ(recovered->consecutive_failures(), 0U);
}

TEST(LoadBalancerTest, ReturnsErrorWithoutHealthyNodes) {
    RoundRobinLoadBalancer balancer(HealthPolicy{1, 100});
    ASSERT_TRUE(balancer.add_node(make_node("a")).has_value());
    BackendNode* node = balancer.select(0).value();
    balancer.report_failure(*node, 0);

    const auto selected = balancer.select(50);
    ASSERT_FALSE(selected.has_value());
    EXPECT_EQ(selected.error(), ErrorCode::NO_AVAILABLE_BACKEND);
    EXPECT_EQ(balancer.available_count(50), 0U);

    EXPECT_EQ(balancer.available_count(100), 1U);
    EXPECT_EQ(balancer.select(100).value()->name(), "a");
}

TEST(LoadBalancerTest, WeightedRoundRobinSpreadsWeight) {
    WeightedRoundRobinLoadBalancer balancer;
    ASSERT_TRUE(balancer.add_node(make_node("heavy", 3)).has_value());
    ASSERT_TRUE(balancer.add_node(make_node("light", 1)).has_value());
    EXPECT_EQ(balancer.name(), "weighted_round_robin");

    std::map<std::string, int> selections;
    for (int attempt = 0; attempt < 8; ++attempt) {
        auto selected = balancer.select(0);
        ASSERT_TRUE(selected.has_value());
        ++selections[selected.value()->name()];
    }
    EXPECT_EQ(selections["heavy"], 6);
    EXPECT_EQ(selections["light"], 2);
}

TEST(LoadBalancerTest, WeightedSkipsUnhealthyNodes) {
    WeightedRoundRobinLoadBalancer balancer(HealthPolicy{1, 1000});
    ASSERT_TRUE(balancer.add_node(make_node("a", 10)).has_value());
    ASSERT_TRUE(balancer.add_node(make_node("b", 1)).has_value());

    BackendNode* heavy = balancer.node_at(0);
    balancer.report_failure(*heavy, 0);
    for (int attempt = 0; attempt < 5; ++attempt) {
        EXPECT_EQ(balancer.select(10).value()->name(), "b");
    }
}

TEST(LoadBalancerTest, RandomOnlyReturnsHealthyNodes) {
    RandomLoadBalancer balancer(1234, HealthPolicy{1, 1000});
    ASSERT_TRUE(balancer.add_node(make_node("a")).has_value());
    ASSERT_TRUE(balancer.add_node(make_node("b")).has_value());
    ASSERT_TRUE(balancer.add_node(make_node("c")).has_value());
    EXPECT_EQ(balancer.name(), "random");

    BackendNode* isolated = balancer.node_at(1);
    balancer.report_failure(*isolated, 0);

    for (int attempt = 0; attempt < 50; ++attempt) {
        auto selected = balancer.select(10);
        ASSERT_TRUE(selected.has_value());
        EXPECT_NE(selected.value()->name(), "b");
    }
}

TEST(LoadBalancerTest, ZeroWeightBecomesOne) {
    const BackendNode node = make_node("a", 0);
    EXPECT_EQ(node.weight(), 1U);
}

TEST(LoadBalancerTest, EnforcesNodeLimit) {
    RoundRobinLoadBalancer balancer;
    for (std::size_t index = 0; index < tinyrpc::CLIENT_MAX_BACKEND_NODE_COUNT; ++index) {
        ASSERT_TRUE(balancer.add_node(make_node("node" + std::to_string(index))).has_value());
    }
    const auto overflow = balancer.add_node(make_node("overflow"));
    ASSERT_FALSE(overflow.has_value());
    EXPECT_EQ(overflow.error(), ErrorCode::LIMIT_EXCEEDED);
    EXPECT_EQ(balancer.node_count(), tinyrpc::CLIENT_MAX_BACKEND_NODE_COUNT);
}

TEST(LoadBalancerTest, NodeIndexLookupIsBoundsChecked) {
    RoundRobinLoadBalancer balancer;
    EXPECT_EQ(balancer.node_at(0), nullptr);
    ASSERT_TRUE(balancer.add_node(make_node("a")).has_value());
    ASSERT_NE(balancer.node_at(0), nullptr);
    EXPECT_EQ(balancer.node_at(0)->port(), 9000);
    EXPECT_EQ(balancer.node_at(1), nullptr);
}

TEST(BackendNodeTest, LatencySamplesBlendWithTheConfiguredDecay) {
    BackendNode node = make_node("a");
    EXPECT_EQ(node.ewma_latency_us(), 0U);

    // The first sample is the average: there is nothing to blend it with yet.
    node.observe_latency(1000);
    EXPECT_EQ(node.ewma_latency_us(), 1000U);

    // A second sample moves the average by the decay only.
    const std::uint64_t decay = tinyrpc::CLIENT_LATENCY_EWMA_DECAY_PERCENT;
    node.observe_latency(6000);
    EXPECT_EQ(node.ewma_latency_us(), (1000U * (100U - decay) + 6000U * decay) / 100U);
}

TEST(BackendNodeTest, AnOutlierSampleIsClamped) {
    BackendNode node = make_node("a");
    node.observe_latency(tinyrpc::CLIENT_MAX_LATENCY_SAMPLE_US * 10);
    EXPECT_EQ(node.ewma_latency_us(), tinyrpc::CLIENT_MAX_LATENCY_SAMPLE_US);
}

TEST(BackendNodeTest, AnAbandonedAttemptExpires) {
    BackendNode node = make_node("a");
    node.begin_attempt(0);
    EXPECT_EQ(node.inflight(), 1U);

    node.expire_attempts(CLIENT_ATTEMPT_IDLE_RESET_MS - 1);
    EXPECT_EQ(node.inflight(), 1U);

    node.expire_attempts(CLIENT_ATTEMPT_IDLE_RESET_MS);
    EXPECT_EQ(node.inflight(), 0U);
}

TEST(P2CTest, PrefersTheFasterNode) {
    P2CLoadBalancer balancer(7);
    ASSERT_TRUE(balancer.add_node(make_node("slow")).has_value());
    ASSERT_TRUE(balancer.add_node(make_node("fast")).has_value());
    balancer.report_latency(*balancer.node_at(0), 5000);
    balancer.report_latency(*balancer.node_at(1), 200);

    for (int attempt = 0; attempt < 20; ++attempt) {
        auto selected = balancer.select(0);
        ASSERT_TRUE(selected.has_value());
        EXPECT_EQ(selected.value()->name(), "fast");
        balancer.report_success(*selected.value());
    }
    EXPECT_EQ(balancer.name(), "p2c_ewma");
}

TEST(P2CTest, SteersAwayFromACongestedNode) {
    P2CLoadBalancer balancer(11);
    ASSERT_TRUE(balancer.add_node(make_node("a")).has_value());
    ASSERT_TRUE(balancer.add_node(make_node("b")).has_value());
    // Equal averages, so the only difference is how many calls each one already has.
    balancer.report_latency(*balancer.node_at(0), 1000);
    balancer.report_latency(*balancer.node_at(1), 1000);

    BackendNode* first = balancer.select(0).value();
    EXPECT_EQ(first->inflight(), 1U);

    // Two candidates, so the pair is always both of them and the free node wins.
    for (int attempt = 0; attempt < 5; ++attempt) {
        BackendNode* next = balancer.select(0).value();
        EXPECT_NE(next, first);
        EXPECT_EQ(next->inflight(), 1U);
        balancer.report_success(*next);
    }
    EXPECT_EQ(first->inflight(), 1U);

    balancer.report_success(*first);
    EXPECT_EQ(first->inflight(), 0U);
}

TEST(P2CTest, SpreadsAcrossNodesWithNothingToChooseBetween) {
    P2CLoadBalancer balancer(3);
    ASSERT_TRUE(balancer.add_node(make_node("a")).has_value());
    ASSERT_TRUE(balancer.add_node(make_node("b")).has_value());
    balancer.report_latency(*balancer.node_at(0), 1000);
    balancer.report_latency(*balancer.node_at(1), 1000);

    std::map<std::string, int> picks;
    for (int attempt = 0; attempt < 40; ++attempt) {
        BackendNode* selected = balancer.select(0).value();
        ++picks[selected->name()];
        balancer.report_success(*selected);
    }
    // A tie is broken by the first draw, not by index, so both nodes see traffic.
    EXPECT_GT(picks["a"], 0);
    EXPECT_GT(picks["b"], 0);
}

TEST(P2CTest, HandlesASingleNode) {
    P2CLoadBalancer balancer(5);
    ASSERT_TRUE(balancer.add_node(make_node("only")).has_value());
    BackendNode* first = balancer.select(0).value();
    EXPECT_EQ(first->name(), "only");
    EXPECT_EQ(first->inflight(), 1U);
    BackendNode* second = balancer.select(0).value();
    EXPECT_EQ(second, first);
    EXPECT_EQ(second->inflight(), 2U);
    balancer.report_failure(*second, 0);
    EXPECT_EQ(second->inflight(), 1U);
}

TEST(P2CTest, SkipsIsolatedNodes) {
    P2CLoadBalancer balancer(13);
    ASSERT_TRUE(balancer.add_node(make_node("a")).has_value());
    ASSERT_TRUE(balancer.add_node(make_node("b")).has_value());
    BackendNode* isolated = balancer.node_at(0);
    for (std::uint32_t attempt = 0; attempt < tinyrpc::CLIENT_FAILURE_THRESHOLD; ++attempt) {
        balancer.report_failure(*isolated, 0);
    }
    ASSERT_TRUE(isolated->isolated());
    for (int attempt = 0; attempt < 10; ++attempt) {
        auto selected = balancer.select(10);
        ASSERT_TRUE(selected.has_value());
        EXPECT_EQ(selected.value()->name(), "b");
        balancer.report_success(*selected.value());
    }
}

}  // namespace
