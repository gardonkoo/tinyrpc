#include "tinyrpc/governance/load_balancer.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>

#include <gtest/gtest.h>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::governance::BackendNode;
using tinyrpc::governance::HealthPolicy;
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

}  // namespace
