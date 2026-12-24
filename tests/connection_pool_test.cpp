#include "tinyrpc/rpc/connection_pool.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::rpc::ConnectionPool;
using tinyrpc::rpc::ConnectionPoolOptions;
using tinyrpc::rpc::RpcServer;

class ConnectionPoolTest : public ::testing::Test {
protected:
    void SetUp() override {
        const Expected<void> echo = server_.register_service(
            "Echo", [](std::string_view method, tinyrpc::BufferView request) -> Expected<Buffer> {
                if (method != "Echo") {
                    return ErrorCode::METHOD_NOT_FOUND;
                }
                Buffer response;
                response.append(std::string_view("pong:"));
                response.append(request);
                return response;
            });
        ASSERT_TRUE(echo.has_value());
        ASSERT_TRUE(reactor_.open().has_value());
        ASSERT_TRUE(server_.start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_.stop();
    }

    static Buffer payload(std::string_view text) {
        Buffer buffer;
        buffer.append(text);
        return buffer;
    }

    DefaultReactor reactor_;
    RpcServer server_{reactor_};
    std::thread loop_;
};

TEST_F(ConnectionPoolTest, ReusesIdleChannel) {
    ConnectionPool pool("127.0.0.1", server_.port());
    {
        auto lease = pool.acquire(0);
        ASSERT_TRUE(lease.has_value()) << std::string(tinyrpc::to_string(lease.error()));
        const Buffer request = payload("ping");
        const auto response = lease->call("Echo", "Echo", request.view());
        ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
        EXPECT_EQ(response.value().to_string(), "pong:ping");
    }
    EXPECT_EQ(pool.live_count(), 1U);
    EXPECT_EQ(pool.idle_count(), 1U);
    EXPECT_EQ(pool.created_count(), 1U);

    {
        auto lease = pool.acquire(ConnectionPool::now_ms());
        ASSERT_TRUE(lease.has_value());
        const Buffer request = payload("again");
        const auto response = lease->call("Echo", "Echo", request.view());
        ASSERT_TRUE(response.has_value());
        EXPECT_EQ(response.value().to_string(), "pong:again");
    }
    EXPECT_EQ(pool.created_count(), 1U);
    EXPECT_EQ(server_.request_count(), 2U);
}

TEST_F(ConnectionPoolTest, RejectsWhenNodeIsExhausted) {
    ConnectionPoolOptions options;
    options.max_connections = 1;
    ConnectionPool pool("127.0.0.1", server_.port(), options);

    auto first = pool.acquire(0);
    ASSERT_TRUE(first.has_value());
    const Buffer request = payload("first");
    ASSERT_TRUE(first->call("Echo", "Echo", request.view()).has_value());
    const auto second = pool.acquire(0);
    ASSERT_FALSE(second.has_value());
    EXPECT_EQ(second.error(), ErrorCode::RESOURCE_EXHAUSTED);

    // Dropping the outstanding lease parks the connected channel for reuse.
    first = Expected<tinyrpc::rpc::ConnectionLease>(ErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(pool.live_count(), 1U);
    EXPECT_EQ(pool.idle_count(), 1U);
    const auto reused = pool.acquire(0);
    ASSERT_TRUE(reused.has_value());
    EXPECT_EQ(pool.created_count(), 1U);
}

TEST_F(ConnectionPoolTest, DropsExpiredIdleChannel) {
    ConnectionPoolOptions options;
    options.idle_timeout_ms = 1;
    ConnectionPool pool("127.0.0.1", server_.port(), options);

    {
        auto lease = pool.acquire(0);
        ASSERT_TRUE(lease.has_value());
        const Buffer request = payload("first");
        ASSERT_TRUE(lease->call("Echo", "Echo", request.view()).has_value());
    }
    ASSERT_EQ(pool.idle_count(), 1U);

    const std::uint64_t later = ConnectionPool::now_ms() + 100;
    {
        auto lease = pool.acquire(later);
        ASSERT_TRUE(lease.has_value());
    }
    EXPECT_EQ(pool.dropped_count(), 1U);
    EXPECT_EQ(pool.created_count(), 2U);
}

TEST_F(ConnectionPoolTest, DropsDisconnectedChannel) {
    ConnectionPool pool("127.0.0.1", server_.port());
    {
        auto lease = pool.acquire(0);
        ASSERT_TRUE(lease.has_value());
        const Buffer request = payload("first");
        ASSERT_TRUE(lease->call("Echo", "Echo", request.view()).has_value());
        lease->channel()->close();
    }
    EXPECT_EQ(pool.idle_count(), 0U);
    EXPECT_EQ(pool.dropped_count(), 1U);
    EXPECT_EQ(pool.live_count(), 0U);

    auto lease = pool.acquire(0);
    ASSERT_TRUE(lease.has_value());
    EXPECT_EQ(pool.created_count(), 2U);
}

TEST_F(ConnectionPoolTest, SharedBudgetCapsChannelsAcrossPools) {
    auto budget = std::make_shared<tinyrpc::rpc::ConnectionBudget>(1);
    ConnectionPool first_pool("127.0.0.1", server_.port());
    ConnectionPool second_pool("127.0.0.1", server_.port());
    ASSERT_TRUE(first_pool.set_budget(budget));
    ASSERT_TRUE(second_pool.set_budget(budget));

    {
        auto first = first_pool.acquire(0);
        ASSERT_TRUE(first.has_value());
        const Buffer request = payload("one");
        ASSERT_TRUE(first->call("Echo", "Echo", request.view()).has_value());
        EXPECT_EQ(budget->live_count(), 1U);

        // The budget is full, so the second pool cannot open a channel even
        // though its own per-node cap is untouched.
        const auto second = second_pool.acquire(0);
        ASSERT_FALSE(second.has_value());
        EXPECT_EQ(second.error(), ErrorCode::RESOURCE_EXHAUSTED);
    }
    // Dropping the first lease parks it, so the budget is still held.
    EXPECT_EQ(budget->live_count(), 1U);

    // Closing the parked channel returns the slot to the budget.
    {
        auto reuse = first_pool.acquire(0);
        ASSERT_TRUE(reuse.has_value());
        reuse->channel()->close();
    }
    EXPECT_EQ(budget->live_count(), 0U);
    const auto second = second_pool.acquire(0);
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(budget->live_count(), 1U);
}

TEST_F(ConnectionPoolTest, RefusalsAreCountedOnlyWhenTheBudgetIsTheReason) {
    // Two different caps can refuse a new channel, and an operator deciding whether to raise
    // the budget or to look at one node needs them apart. The budget keeps its own count so
    // that "refused_count() is zero" means the process wide cap was never the reason.
    auto budget = std::make_shared<tinyrpc::rpc::ConnectionBudget>(1);
    ConnectionPoolOptions tight;
    tight.max_connections = 1;
    ConnectionPool limited("127.0.0.1", server_.port(), tight);
    ConnectionPool shared("127.0.0.1", server_.port());
    ASSERT_TRUE(limited.set_budget(budget));
    ASSERT_TRUE(shared.set_budget(budget));
    EXPECT_EQ(budget->refused_count(), 0U);

    {
        auto first = limited.acquire(0);
        ASSERT_TRUE(first.has_value());
        // This pool is out of its own slots, which is not a budget refusal.
        const auto node_full = limited.acquire(0);
        ASSERT_FALSE(node_full.has_value());
        EXPECT_EQ(node_full.error(), ErrorCode::RESOURCE_EXHAUSTED);
        EXPECT_EQ(budget->refused_count(), 0U);

        // This one had a free node slot and was stopped by the shared budget.
        const auto process_full = shared.acquire(0);
        ASSERT_FALSE(process_full.has_value());
        EXPECT_EQ(process_full.error(), ErrorCode::RESOURCE_EXHAUSTED);
        EXPECT_EQ(budget->refused_count(), 1U);
    }
}

TEST_F(ConnectionPoolTest, BudgetCoversChannelsThatPredateIt) {
    auto budget = std::make_shared<tinyrpc::rpc::ConnectionBudget>(2);
    ConnectionPool pool("127.0.0.1", server_.port());
    auto first = pool.acquire(0);
    ASSERT_TRUE(first.has_value());
    const Buffer request = payload("ping");
    ASSERT_TRUE(first->call("Echo", "Echo", request.view()).has_value());
    EXPECT_EQ(budget->live_count(), 0U);

    // Attaching after the fact charges the channel that is already open, so the
    // budget and the pool never disagree about how many sockets are in use.
    ASSERT_TRUE(pool.set_budget(budget));
    EXPECT_EQ(budget->live_count(), 1U);

    // A second channel is charged as usual while the first is still leased.
    auto second = pool.acquire(0);
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(second->call("Echo", "Echo", request.view()).has_value());
    ASSERT_EQ(pool.live_count(), 2U);
    EXPECT_EQ(budget->live_count(), 2U);

    // A budget too small for the channels already open is refused outright
    // instead of silently overcommitting.
    auto tiny = std::make_shared<tinyrpc::rpc::ConnectionBudget>(1);
    EXPECT_FALSE(pool.set_budget(tiny));
    EXPECT_EQ(tiny->live_count(), 0U);
    EXPECT_EQ(budget->live_count(), 2U);

    second = Expected<tinyrpc::rpc::ConnectionLease>(ErrorCode::INTERNAL_ERROR);
    first = Expected<tinyrpc::rpc::ConnectionLease>(ErrorCode::INTERNAL_ERROR);
}

TEST_F(ConnectionPoolTest, ReleasesBudgetWhenPoolDies) {
    auto budget = std::make_shared<tinyrpc::rpc::ConnectionBudget>(4);
    {
        ConnectionPool pool("127.0.0.1", server_.port());
        ASSERT_TRUE(pool.set_budget(budget));
        auto lease = pool.acquire(0);
        ASSERT_TRUE(lease.has_value());
        const Buffer request = payload("one");
        ASSERT_TRUE(lease->call("Echo", "Echo", request.view()).has_value());
        EXPECT_EQ(budget->live_count(), 1U);
    }
    EXPECT_EQ(budget->live_count(), 0U);
}

// A unary call does not need a connection to itself, so the pool lends the channel it already
// has instead of opening one per call. What this checks is the identity, not a count: the
// second caller seeing the same object is what makes the connection shared.
TEST_F(ConnectionPoolTest, LendsTheSameChannelBeforeTheFirstIsGivenBack) {
    tinyrpc::rpc::SharedChannelPool pool("127.0.0.1", server_.port());
    const Buffer request = payload("ping");

    const auto first = pool.acquire(0);
    ASSERT_TRUE(first.has_value()) << std::string(tinyrpc::to_string(first.error()));
    ASSERT_TRUE(first.value()->call("Echo", "Echo", request.view()).has_value());

    const auto second = pool.acquire(0);
    ASSERT_TRUE(second.has_value()) << std::string(tinyrpc::to_string(second.error()));
    EXPECT_EQ(first.value().get(), second.value().get());
    EXPECT_EQ(pool.created_count(), 1U);
    EXPECT_EQ(pool.live_count(), 1U);

    const auto answer = second.value()->call("Echo", "Echo", request.view());
    ASSERT_TRUE(answer.has_value()) << std::string(tinyrpc::to_string(answer.error()));
    EXPECT_EQ(answer.value().to_string(), "pong:ping");
}

// The pool keeps its own reference, so a channel stays warm after the caller lets go and the
// next call costs no handshake. That is the whole point of sharing rather than leasing.
TEST_F(ConnectionPoolTest, KeepsTheChannelWarmAfterTheCallerLetsGo) {
    tinyrpc::rpc::SharedChannelPool pool("127.0.0.1", server_.port());
    const Buffer request = payload("warm");

    tinyrpc::rpc::RpcChannel* borrowed = nullptr;
    {
        const auto channel = pool.acquire(0);
        ASSERT_TRUE(channel.has_value()) << std::string(tinyrpc::to_string(channel.error()));
        borrowed = channel.value().get();
        ASSERT_TRUE(channel.value()->call("Echo", "Echo", request.view()).has_value());
    }

    const auto again = pool.acquire(0);
    ASSERT_TRUE(again.has_value()) << std::string(tinyrpc::to_string(again.error()));
    EXPECT_EQ(again.value().get(), borrowed);
    EXPECT_EQ(pool.created_count(), 1U);
}

// Draining lets go of every channel no call is on and refuses new loans; the connection is
// closed rather than left to a node nobody can select any more.
TEST_F(ConnectionPoolTest, DrainsToNothingOnceNoCallIsOnAChannel) {
    tinyrpc::rpc::SharedChannelPool pool("127.0.0.1", server_.port());
    const Buffer request = payload("drain");
    {
        const auto channel = pool.acquire(0);
        ASSERT_TRUE(channel.has_value()) << std::string(tinyrpc::to_string(channel.error()));
        ASSERT_TRUE(channel.value()->call("Echo", "Echo", request.view()).has_value());
    }
    EXPECT_EQ(pool.live_count(), 1U);

    pool.begin_drain();
    EXPECT_EQ(pool.live_count(), 0U);
    EXPECT_EQ(pool.acquire(0).error(), ErrorCode::CONNECTION_CLOSED);
}

}  // namespace
