#include "tinyrpc/governance/load_balancer.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <utility>

#include <gtest/gtest.h>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"

namespace {

using tinyrpc::CLIENT_ATTEMPT_IDLE_RESET_MS;
using tinyrpc::ErrorCode;
using tinyrpc::governance::BackendNode;
using tinyrpc::governance::ConsistentHashLoadBalancer;
using tinyrpc::governance::HealthPolicy;
using tinyrpc::governance::P2CLoadBalancer;
using tinyrpc::governance::RandomLoadBalancer;
using tinyrpc::governance::RoundRobinLoadBalancer;
using tinyrpc::governance::WeightedRoundRobinLoadBalancer;
using tinyrpc::governance::ZonePolicy;

BackendNode make_node(const std::string& name, std::uint32_t weight = 1) {
    return BackendNode(name, "127.0.0.1", 9000, weight);
}

BackendNode make_zoned_node(const std::string& name, const std::string& zone,
                            std::uint32_t weight = 1) {
    return BackendNode(name, "127.0.0.1", 9000, weight, zone);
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

// The guard is the one place that closes the count, so every exit a call has -- settle, fail, or
// simply dying -- leaves the node at zero instead of looking busy to a load aware strategy.
TEST(AttemptGuardTest, ClosesTheCountOnEveryExit) {
    using tinyrpc::governance::AttemptGuard;

    P2CLoadBalancer settled(7);
    ASSERT_TRUE(settled.add_node(make_node("a")).has_value());
    BackendNode* node = settled.select(0).value();
    EXPECT_EQ(node->inflight(), 1U);
    {
        AttemptGuard guard(&settled, node);
        guard.succeed();
    }
    EXPECT_EQ(node->inflight(), 0U);
    EXPECT_EQ(node->consecutive_failures(), 0U);

    P2CLoadBalancer failed(7);
    ASSERT_TRUE(failed.add_node(make_node("b")).has_value());
    BackendNode* second = failed.select(0).value();
    {
        AttemptGuard guard(&failed, second);
        guard.fail(10);
    }
    EXPECT_EQ(second->inflight(), 0U);
    EXPECT_EQ(second->consecutive_failures(), 1U);
}

// A guard that dies unsettled still returns the count, and does so without touching health: a
// request the peer refused is not evidence about the node.
TEST(AttemptGuardTest, AGuardThatDiesUnsettledOnlyReturnsTheCount) {
    using tinyrpc::governance::AttemptGuard;

    P2CLoadBalancer balancer(3);
    ASSERT_TRUE(balancer.add_node(make_node("a")).has_value());
    BackendNode* node = balancer.select(0).value();
    ASSERT_EQ(node->inflight(), 1U);
    {
        AttemptGuard guard(&balancer, node);
        EXPECT_TRUE(guard.active());
    }
    EXPECT_FALSE(node->isolated());
    EXPECT_EQ(node->consecutive_failures(), 0U);
    EXPECT_EQ(node->inflight(), 0U);
}

// Moving the guard is what lets a facade hand the attempt to the handle that outlives the call,
// and the count is closed once no matter how many times it changed owner.
TEST(AttemptGuardTest, MovingTheGuardKeepsOneCount) {
    using tinyrpc::governance::AttemptGuard;

    P2CLoadBalancer balancer(5);
    ASSERT_TRUE(balancer.add_node(make_node("a")).has_value());
    BackendNode* node = balancer.select(0).value();
    {
        AttemptGuard first(&balancer, node);
        AttemptGuard second(std::move(first));
        EXPECT_TRUE(second.active());
        EXPECT_EQ(node->inflight(), 1U);  // the owner changed, the open count did not
    }
    EXPECT_EQ(node->inflight(), 0U);  // and it is closed exactly once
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

TEST(ConsistentHashTest, KeepsOneKeyOnOneNode) {
    ConsistentHashLoadBalancer balancer;
    ASSERT_TRUE(balancer.add_node(make_node("a")).has_value());
    ASSERT_TRUE(balancer.add_node(make_node("b")).has_value());
    ASSERT_TRUE(balancer.add_node(make_node("c")).has_value());
    EXPECT_EQ(balancer.name(), "consistent_hash");

    const std::string key = "user-42";
    const std::string placed = balancer.select(0, key).value()->name();
    for (int attempt = 0; attempt < 32; ++attempt) {
        EXPECT_EQ(balancer.select(0, key).value()->name(), placed);
    }

    // The placement is a function of the key and the node set, not of the order the
    // balancer happened to be built in: a second deployment answers the same way.
    ConsistentHashLoadBalancer twin;
    ASSERT_TRUE(twin.add_node(make_node("a")).has_value());
    ASSERT_TRUE(twin.add_node(make_node("b")).has_value());
    ASSERT_TRUE(twin.add_node(make_node("c")).has_value());
    EXPECT_EQ(twin.select(0, key).value()->name(), placed);
}

TEST(ConsistentHashTest, SpreadsTheCallsThatCarryNoKey) {
    ConsistentHashLoadBalancer balancer;
    ASSERT_TRUE(balancer.add_node(make_node("a")).has_value());
    ASSERT_TRUE(balancer.add_node(make_node("b")).has_value());
    ASSERT_TRUE(balancer.add_node(make_node("c")).has_value());

    std::map<std::string, int> seen;
    for (int call = 0; call < 30; ++call) {
        ++seen[balancer.select(0).value()->name()];
    }
    EXPECT_EQ(seen.size(), 3U);
    EXPECT_EQ(seen["a"], 10);
}

TEST(ConsistentHashTest, MovesOnlyTheKeysOfTheNodeThatLeft) {
    ConsistentHashLoadBalancer before;
    ASSERT_TRUE(before.add_node(make_node("a")).has_value());
    ASSERT_TRUE(before.add_node(make_node("b")).has_value());
    ASSERT_TRUE(before.add_node(make_node("c")).has_value());

    std::map<std::string, std::string> placed;
    for (int index = 0; index < 2000; ++index) {
        const std::string key = "key-" + std::to_string(index);
        placed[key] = before.select(0, key).value()->name();
    }

    ConsistentHashLoadBalancer after;
    ASSERT_TRUE(after.add_node(make_node("a")).has_value());
    ASSERT_TRUE(after.add_node(make_node("c")).has_value());

    std::size_t moved = 0;
    for (const auto& entry : placed) {
        const std::string now = after.select(0, entry.first).value()->name();
        if (now == entry.second) {
            continue;
        }
        ++moved;
        // A key that moved has to be one that was on the node that left. Anything else
        // would mean the surviving nodes were reshuffled, which is the cost rendezvous
        // hashing exists to avoid.
        EXPECT_EQ(entry.second, "b");
    }
    EXPECT_GT(moved, 0U);
    EXPECT_LT(moved, placed.size() / 2);
}

TEST(ConsistentHashTest, GivesAHeavierNodeProportionallyMoreKeys) {
    ConsistentHashLoadBalancer balancer;
    ASSERT_TRUE(balancer.add_node(make_node("light", 1)).has_value());
    ASSERT_TRUE(balancer.add_node(make_node("heavy", 3)).has_value());

    int heavy = 0;
    const int keys = 4000;
    for (int index = 0; index < keys; ++index) {
        if (balancer.select(0, "k" + std::to_string(index)).value()->name() == "heavy") {
            ++heavy;
        }
    }
    const double share = static_cast<double>(heavy) / keys;
    // Three to one is 0.75. A hash is not a quota, so the band is wide enough to be honest
    // about sampling noise and narrow enough to catch a weight that is ignored.
    EXPECT_GT(share, 0.68);
    EXPECT_LT(share, 0.82);
}

TEST(ZoneTest, PrefersTheLocalReplica) {
    RoundRobinLoadBalancer balancer;
    ASSERT_TRUE(balancer.add_node(make_zoned_node("local-1", "eu-west")).has_value());
    ASSERT_TRUE(balancer.add_node(make_zoned_node("far-1", "us-east")).has_value());
    ASSERT_TRUE(balancer.add_node(make_zoned_node("far-2", "us-east")).has_value());
    balancer.set_zone_policy(ZonePolicy{"eu-west", false});
    EXPECT_EQ(balancer.zone_policy().local_zone, "eu-west");

    for (int attempt = 0; attempt < 8; ++attempt) {
        EXPECT_EQ(balancer.select(0).value()->name(), "local-1");
    }
}

TEST(ZoneTest, FallsBackToAnotherZoneWhenTheLocalOneIsGone) {
    RoundRobinLoadBalancer balancer;
    ASSERT_TRUE(balancer.add_node(make_zoned_node("local-1", "eu-west")).has_value());
    ASSERT_TRUE(balancer.add_node(make_zoned_node("far-1", "us-east")).has_value());
    balancer.set_zone_policy(ZonePolicy{"eu-west", false});

    BackendNode* local = balancer.select(0).value();
    ASSERT_EQ(local->name(), "local-1");
    balancer.retire(local);
    EXPECT_EQ(balancer.select(0).value()->name(), "far-1");
}

TEST(ZoneTest, StrictZoneRefusesToCross) {
    RoundRobinLoadBalancer balancer(HealthPolicy{1, 1000});
    ASSERT_TRUE(balancer.add_node(make_zoned_node("local-1", "eu-west")).has_value());
    ASSERT_TRUE(balancer.add_node(make_zoned_node("far-1", "us-east")).has_value());
    balancer.set_zone_policy(ZonePolicy{"eu-west", true});

    BackendNode* local = balancer.select(0).value();
    ASSERT_EQ(local->name(), "local-1");
    balancer.report_failure(*local, 10);

    const auto selected = balancer.select(0);
    ASSERT_FALSE(selected.has_value());
    EXPECT_EQ(selected.error(), ErrorCode::NO_AVAILABLE_BACKEND);
}

TEST(ZoneTest, AnUndeclaredZoneIsNeverTheLocalOne) {
    RoundRobinLoadBalancer balancer;
    ASSERT_TRUE(balancer.add_node(make_node("unzoned")).has_value());
    ASSERT_TRUE(balancer.add_node(make_zoned_node("local-1", "eu-west")).has_value());
    balancer.set_zone_policy(ZonePolicy{"eu-west", false});

    for (int attempt = 0; attempt < 4; ++attempt) {
        EXPECT_EQ(balancer.select(0).value()->name(), "local-1");
    }
}

TEST(ZoneTest, MovesAReplicaInPlace) {
    RoundRobinLoadBalancer balancer;
    // The far replica goes in first and the unzoned one second, so that the turn order says
    // which of the two a policy that cannot honour the zone falls back to.
    ASSERT_TRUE(balancer.add_node(make_zoned_node("far-1", "us-east")).has_value());
    ASSERT_TRUE(balancer.add_node(make_node("one")).has_value());
    balancer.set_zone_policy(ZonePolicy{"eu-west", false});

    // Nothing declares eu-west yet, so the choice crosses zones and takes the first turn.
    EXPECT_EQ(balancer.select(0).value()->name(), "far-1");

    // A registry moves the replica without replacing it, and the preference follows at once:
    // only the moved node is left in the zone, whatever the turn order was.
    balancer.node_at(1)->set_zone("eu-west");
    EXPECT_EQ(balancer.node_at(1)->zone(), "eu-west");
    for (int attempt = 0; attempt < 4; ++attempt) {
        EXPECT_EQ(balancer.select(0).value()->name(), "one");
    }
}

TEST(ZoneTest, AppliesToTheKeyedStrategyToo) {
    ConsistentHashLoadBalancer balancer;
    ASSERT_TRUE(balancer.add_node(make_zoned_node("local-1", "eu-west")).has_value());
    ASSERT_TRUE(balancer.add_node(make_zoned_node("far-1", "us-east")).has_value());
    balancer.set_zone_policy(ZonePolicy{"eu-west", false});

    for (int index = 0; index < 64; ++index) {
        EXPECT_EQ(balancer.select(0, "key-" + std::to_string(index)).value()->name(), "local-1");
    }
}

}  // namespace
