// Constructor knobs: a zero or contradictory setting is clamped to the smallest
// usable value instead of failing later, and the movable handles stay safe when
// they are empty or assigned over.
#include "tinyrpc/concurrency/thread_pool.hpp"
#include "tinyrpc/governance/load_balancer.hpp"
#include "tinyrpc/memory/memory_pool.hpp"
#include "tinyrpc/rpc/connection_pool.hpp"
#include "tinyrpc/rpc/rpc_client.hpp"

#include <memory>
#include <utility>

#include <gtest/gtest.h>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::ErrorCode;

TEST(ThreadPoolOptionsTest, ClampsZeroValuesAndAcceptsASecondStart) {
    tinyrpc::ThreadPool pool(tinyrpc::ThreadPool::Options{0, 0, 0, 0});
    EXPECT_EQ(pool.options().min_workers, 1U);
    EXPECT_EQ(pool.options().max_workers, 1U);
    EXPECT_EQ(pool.options().queue_capacity, 1U);
    EXPECT_EQ(pool.options().idle_timeout_ms, 1U);

    ASSERT_TRUE(pool.start().has_value());
    // A second start is a no-op, not an error.
    EXPECT_TRUE(pool.start().has_value());
    pool.stop();
}

TEST(ThreadPoolOptionsTest, RaisesTheWorkerCapToTheFloor) {
    tinyrpc::ThreadPool pool(tinyrpc::ThreadPool::Options{4, 2, 8, 10});
    EXPECT_EQ(pool.options().min_workers, 4U);
    EXPECT_EQ(pool.options().max_workers, 4U);
}

TEST(MemoryPoolOptionsTest, RoundsThePreallocationUpToAWholeGroup) {
    tinyrpc::MemoryPool pool({0, tinyrpc::MemoryPool::GROUP_SIZE});
    EXPECT_EQ(pool.max_block_count(), tinyrpc::MemoryPool::GROUP_SIZE);
    EXPECT_EQ(pool.total_block_count(), tinyrpc::MemoryPool::GROUP_SIZE);
    EXPECT_GE(pool.free_block_count(), 1U);
}

TEST(MemoryPoolOptionsTest, ClampsAnOversizedCapAndDropsTheExtraPreallocation) {
    tinyrpc::MemoryPool capped(
        {0, tinyrpc::MEMORY_POOL_MAX_BLOCK_COUNT + tinyrpc::MemoryPool::GROUP_SIZE});
    EXPECT_EQ(capped.max_block_count(), tinyrpc::MEMORY_POOL_MAX_BLOCK_COUNT);

    // Two groups asked for, one allowed: the preallocation follows the cap.
    tinyrpc::MemoryPool trimmed(
        {tinyrpc::MemoryPool::GROUP_SIZE * 2, tinyrpc::MemoryPool::GROUP_SIZE});
    EXPECT_EQ(trimmed.max_block_count(), tinyrpc::MemoryPool::GROUP_SIZE);
    EXPECT_EQ(trimmed.total_block_count(), tinyrpc::MemoryPool::GROUP_SIZE);
}

TEST(ConnectionPoolOptionsTest, NormalizesTheKnobsAndTracksTheBudgetHandover) {
    tinyrpc::rpc::ConnectionPoolOptions zero;
    zero.max_connections = 0;
    zero.request_timeout_ms = 0;
    tinyrpc::rpc::ConnectionPool pool("127.0.0.1", 1, zero);

    // No budget is the same budget: nothing to hand over.
    EXPECT_TRUE(pool.set_budget(nullptr));
    auto budget = std::make_shared<tinyrpc::rpc::ConnectionBudget>(4);
    EXPECT_TRUE(pool.set_budget(budget));
    EXPECT_TRUE(pool.set_budget(nullptr));
    EXPECT_EQ(budget->live_count(), 0U);
}

TEST(ConnectionLeaseTest, AnEmptyLeaseRefusesCallsAndSurvivesAMoveAssignment) {
    tinyrpc::rpc::ConnectionLease empty;
    EXPECT_FALSE(empty.valid());
    EXPECT_EQ(empty.call("svc", "method", tinyrpc::BufferView{}).error(),
              ErrorCode::INVALID_ARGUMENT);

    tinyrpc::rpc::ConnectionLease other;
    empty = std::move(other);
    EXPECT_FALSE(empty.valid());
}

TEST(RpcClientOptionsTest, BuildsEveryStrategyAndFreezesTheBalancerOnceANodeExists) {
    tinyrpc::rpc::RpcClientOptions options;
    options.strategy = tinyrpc::rpc::LoadBalanceStrategy::Random;
    tinyrpc::rpc::RpcClient random_client(options);

    options.strategy = tinyrpc::rpc::LoadBalanceStrategy::WeightedRoundRobin;
    tinyrpc::rpc::RpcClient weighted_client(options);
    EXPECT_EQ(weighted_client.set_balancer(nullptr).error(), ErrorCode::INVALID_ARGUMENT);

    options.strategy = tinyrpc::rpc::LoadBalanceStrategy::RoundRobin;
    tinyrpc::rpc::RpcClient client(options);

    EXPECT_EQ(client.set_balancer(nullptr).error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_TRUE(client.set_balancer(std::make_unique<tinyrpc::governance::RandomLoadBalancer>(7U))
                    .has_value());
    ASSERT_TRUE(client.add_node("a", "127.0.0.1", 1).has_value());
    // The pools point at the nodes the balancer owns, so the swap is refused now.
    EXPECT_EQ(
        client.set_balancer(std::make_unique<tinyrpc::governance::RandomLoadBalancer>(9U)).error(),
        ErrorCode::INVALID_ARGUMENT);
    // Every strategy builds; the facade accepts a replacement before any node.
    EXPECT_TRUE(
        random_client.set_balancer(std::make_unique<tinyrpc::governance::RandomLoadBalancer>(1U))
            .has_value());
}

}  // namespace
