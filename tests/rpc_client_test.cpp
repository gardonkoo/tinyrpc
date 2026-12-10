#include "tinyrpc/rpc/rpc_client.hpp"

#include <memory>
#include <string>
#include <string_view>
#include <thread>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/net/epoll_reactor.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::EpollReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::rpc::ConnectionBudget;
using tinyrpc::rpc::RpcClient;
using tinyrpc::rpc::RpcClientOptions;
using tinyrpc::rpc::RpcServer;

class RpcClientTest : public ::testing::Test {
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

    void TearDown() override { stop_server(); }

    // Shuts the backend down so the next call has to fail at connect time.
    void stop_server() {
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

    EpollReactor reactor_;
    RpcServer server_{reactor_};
    std::thread loop_;
};

TEST_F(RpcClientTest, CallsThroughTheGovernanceChain) {
    RpcClient client;
    ASSERT_TRUE(client.add_node("echo", "127.0.0.1", server_.port()).has_value());
    EXPECT_EQ(client.node_count(), 1U);

    const Buffer request = payload("ping");
    const auto response = client.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response.value().to_string(), "pong:ping");

    // A successful call clears the node's failure state and leaves the breaker
    // closed, which is what makes recovery observable.
    EXPECT_EQ(client.breaker().state(), RpcClient::CircuitBreaker::State::Closed);
    EXPECT_EQ(client.balancer().node_at(0)->consecutive_failures(), 0U);
    EXPECT_EQ(server_.request_count(), 1U);
}

TEST_F(RpcClientTest, RejectsWhenTheBucketIsDry) {
    RpcClientOptions options;
    options.rate_per_second = 1.0;
    options.burst_capacity = 1.0;
    RpcClient client(options);
    ASSERT_TRUE(client.add_node("echo", "127.0.0.1", server_.port()).has_value());

    const Buffer request = payload("first");
    ASSERT_TRUE(client.call("Echo", "Echo", request.view()).has_value());

    const auto rejected = client.call("Echo", "Echo", request.view());
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error(), ErrorCode::OVERLOADED);
    EXPECT_EQ(client.limiter().rejected_count(), 1U);
    EXPECT_EQ(server_.request_count(), 1U);
}

TEST_F(RpcClientTest, OpensTheBreakerAfterBackendFailures) {
    RpcClientOptions options;
    options.breaker.failure_threshold = 2;
    RpcClient client(options);
    ASSERT_TRUE(client.add_node("echo", "127.0.0.1", server_.port()).has_value());
    stop_server();

    const Buffer request = payload("unreachable");
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto failed = client.call("Echo", "Echo", request.view());
        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(failed.error(), ErrorCode::SOCKET_ERROR);
    }

    // The third call never reaches the backend: the breaker fails it fast.
    const auto rejected = client.call("Echo", "Echo", request.view());
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error(), ErrorCode::CIRCUIT_OPEN);
    EXPECT_EQ(client.breaker().state(), RpcClient::CircuitBreaker::State::Open);
}

TEST_F(RpcClientTest, ReportsNoAvailableBackendOnceTheOnlyNodeIsIsolated) {
    RpcClientOptions options;
    options.health.failure_threshold = 1;
    options.health.isolation_window_ms = 60000;
    RpcClient client(options);
    ASSERT_TRUE(client.add_node("echo", "127.0.0.1", server_.port()).has_value());
    stop_server();

    const Buffer request = payload("unreachable");
    ASSERT_FALSE(client.call("Echo", "Echo", request.view()).has_value());
    ASSERT_TRUE(client.balancer().node_at(0)->isolated());

    // A node that never answers must not take every later call down with it:
    // the balancer reports the topology problem instead of retrying blindly.
    const auto rejected = client.call("Echo", "Echo", request.view());
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error(), ErrorCode::NO_AVAILABLE_BACKEND);
}

TEST_F(RpcClientTest, RejectedRequestDoesNotIsolateTheNode) {
    RpcClientOptions options;
    options.health.failure_threshold = 1;
    RpcClient client(options);
    ASSERT_TRUE(client.add_node("echo", "127.0.0.1", server_.port()).has_value());

    const Buffer request = payload("ping");
    const auto missing = client.call("Echo", "NoSuchMethod", request.view());
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error(), ErrorCode::METHOD_NOT_FOUND);
    EXPECT_FALSE(client.balancer().node_at(0)->isolated());
    EXPECT_EQ(client.breaker().state(), RpcClient::CircuitBreaker::State::Closed);

    // The node is still usable, which is the point of not counting app errors.
    ASSERT_TRUE(client.call("Echo", "Echo", request.view()).has_value());
}

TEST_F(RpcClientTest, BudgetCapsChannelsAcrossNodes) {
    auto budget = std::make_shared<ConnectionBudget>(1);
    RpcClientOptions options;
    options.budget = budget;
    RpcClient client(options);
    ASSERT_TRUE(client.add_node("first", "127.0.0.1", server_.port()).has_value());
    ASSERT_TRUE(client.add_node("second", "127.0.0.1", server_.port()).has_value());

    const Buffer request = payload("ping");
    ASSERT_TRUE(client.call("Echo", "Echo", request.view()).has_value());
    EXPECT_EQ(budget->live_count(), 1U);

    // Round robin picked the second node, and the shared budget refuses to open
    // a second channel for it.
    const auto second_node = client.call("Echo", "Echo", request.view());
    ASSERT_FALSE(second_node.has_value());
    EXPECT_EQ(second_node.error(), ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_EQ(budget->live_count(), 1U);
}

TEST_F(RpcClientTest, RejectsBalancerReplacementAfterNodesExist) {
    RpcClient client;
    ASSERT_TRUE(client.add_node("echo", "127.0.0.1", server_.port()).has_value());
    EXPECT_FALSE(client.set_balancer(std::unique_ptr<RpcClient::LoadBalancer>()).has_value());
}

}  // namespace
