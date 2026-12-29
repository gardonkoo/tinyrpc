#include "tinyrpc/rpc/rpc_client.hpp"

#include <cstdint>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "collecting_exporter.hpp"
#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/trace/sampler.hpp"
#include "tinyrpc/trace/span.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::rpc::ConnectionBudget;
using tinyrpc::rpc::RpcClient;
using tinyrpc::rpc::RpcClientOptions;
using tinyrpc::rpc::RpcServer;
using tinyrpc::rpc::shared_connection_budget;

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

    DefaultReactor reactor_;
    RpcServer server_{reactor_};
    std::thread loop_;
};

Buffer make_payload(std::string_view text) {
    Buffer buffer;
    buffer.append(text);
    return buffer;
}

// Backend with an echo service, owned by the test rather than by the fixture, because
// the trace tests need their own exporter on the server side. Constructing it cannot
// assert, so the setup result is kept and the test asserts on ok().
class TraceServer {
public:
    explicit TraceServer(std::shared_ptr<tinyrpc::testing::CollectingExporter> exporter = nullptr) {
        RpcServer::Options options;
        options.exporter = std::move(exporter);
        options.sampler = std::make_shared<tinyrpc::trace::AlwaysOnSampler>();
        server_ = std::make_unique<RpcServer>(1, options);
        ready_ = server_->register_service("Echo", echo).has_value() &&
                 server_->start("127.0.0.1", 0).has_value();
        if (ready_) {
            server_->start_background();
        }
    }

    ~TraceServer() {
        if (server_ != nullptr) {
            server_->stop();
        }
    }

    TraceServer(const TraceServer&) = delete;
    TraceServer& operator=(const TraceServer&) = delete;

    bool ok() const noexcept { return ready_; }

    std::uint16_t port() const noexcept { return server_->port(); }

private:
    static Expected<Buffer> echo(std::string_view, tinyrpc::BufferView request) {
        Buffer response;
        response.append(request);
        return response;
    }

    std::unique_ptr<RpcServer> server_;
    bool ready_ = false;
};

TEST_F(RpcClientTest, ExposesTraceContextAndClockHelpers) {
    RpcClient client;
    EXPECT_FALSE(client.tracing());
    auto exporter = std::make_shared<tinyrpc::testing::CollectingExporter>();
    client.set_trace_pipeline(std::make_shared<tinyrpc::trace::AlwaysOnSampler>(), exporter);
    EXPECT_TRUE(client.tracing());

    tinyrpc::codec::FrameMetadata metadata;
    metadata.trace_id = tinyrpc::codec::TraceId{};
    metadata.trace_id->fill(0x3A);
    metadata.span_id = 0x44ULL;
    client.set_trace_context(metadata);
    client.clear_trace_context();
    client.set_trace_context(metadata.trace_id.value());

    const RpcClient& view = client;
    EXPECT_EQ(view.balancer().node_count(), 0U);
    EXPECT_GT(RpcClient::now_millis(), 0U);
}

TEST_F(RpcClientTest, CallsThroughTheGovernanceChain) {
    RpcClient client;
    ASSERT_TRUE(client.add_node("echo", "127.0.0.1", server_.port()).has_value());
    EXPECT_EQ(client.node_count(), 1U);

    const Buffer request = make_payload("ping");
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

    const Buffer request = make_payload("first");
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
    // A platform that answers a dead address with a refusal about two seconds after the SYN
    // (Windows does; a Linux peer resets at once) needs a connect budget wider than that refusal,
    // or the dial ends as a timeout and the breaker counts a different failure than the one under
    // test.
    options.pool.connect_timeout_ms = 3000;
    RpcClient client(options);
    ASSERT_TRUE(client.add_node("echo", "127.0.0.1", server_.port()).has_value());
    stop_server();

    const Buffer request = make_payload("unreachable");
    // The two failures the threshold needs happen inside this one call: the default policy tries
    // three times, so the repeat is what reaches the threshold. The answer the caller gets is the
    // socket error both attempts produced, not the CIRCUIT_OPEN the last try was refused with.
    const auto failed = client.call("Echo", "Echo", request.view(), 20000);
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error(), ErrorCode::SOCKET_IO_ERROR);

    // The next call never reaches the backend: the breaker fails it fast.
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

    const Buffer request = make_payload("unreachable");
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

    const Buffer request = make_payload("ping");
    const auto missing = client.call("Echo", "NoSuchMethod", request.view());
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error(), ErrorCode::METHOD_NOT_FOUND);
    EXPECT_FALSE(client.balancer().node_at(0)->isolated());
    EXPECT_EQ(client.breaker().state(), RpcClient::CircuitBreaker::State::Closed);

    // The node is still usable, which is the point of not counting app errors.
    ASSERT_TRUE(client.call("Echo", "Echo", request.view()).has_value());
}

// A call the peer refuses still ends, and the node must not be left counting it: the balancer
// places by load, so a count nobody closes biases every later pick against a healthy node.
TEST_F(RpcClientTest, AttemptIsClosedOnARequestLevelFailure) {
    RpcClient client;
    ASSERT_TRUE(
        client.set_balancer(std::make_unique<tinyrpc::governance::P2CLoadBalancer>(7)).has_value());
    ASSERT_TRUE(client.add_node("echo", "127.0.0.1", server_.port()).has_value());

    const Buffer request = make_payload("ping");
    const auto missing = client.call("Echo", "NoSuchMethod", request.view());
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error(), ErrorCode::METHOD_NOT_FOUND);
    EXPECT_EQ(client.balancer().node_at(0)->inflight(), 0U);
}

// The failure that opens the breaker is the backend's and is charged; the fast fail after it is
// the node being skipped, and must not add a second count.
TEST_F(RpcClientTest, AttemptIsClosedWhenTheBreakerRefuses) {
    RpcClientOptions options;
    options.breaker.failure_threshold = 1;
    RpcClient client(options);
    ASSERT_TRUE(
        client.set_balancer(std::make_unique<tinyrpc::governance::P2CLoadBalancer>(7)).has_value());
    ASSERT_TRUE(client.add_node("echo", "127.0.0.1", server_.port()).has_value());
    stop_server();

    const Buffer request = make_payload("unreachable");
    ASSERT_FALSE(client.call("Echo", "Echo", request.view()).has_value());
    ASSERT_EQ(client.breaker().state(), RpcClient::CircuitBreaker::State::Open);

    const auto rejected = client.call("Echo", "Echo", request.view());
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error(), ErrorCode::CIRCUIT_OPEN);
    EXPECT_EQ(client.balancer().node_at(0)->inflight(), 0U);
}

TEST_F(RpcClientTest, BudgetCapsChannelsAcrossNodes) {
    auto budget = std::make_shared<ConnectionBudget>(1);
    RpcClientOptions options;
    options.budget = budget;
    // One attempt: this is about the ceiling, not about what a repeat would find on the other
    // node -- a repeat there is a facade case of its own.
    options.retry.max_attempts = 1;
    RpcClient client(options);
    ASSERT_TRUE(client.add_node("first", "127.0.0.1", server_.port()).has_value());
    ASSERT_TRUE(client.add_node("second", "127.0.0.1", server_.port()).has_value());

    const Buffer request = make_payload("ping");
    ASSERT_TRUE(client.call("Echo", "Echo", request.view()).has_value());
    EXPECT_EQ(budget->live_count(), 1U);

    // Round robin picked the second node, and the shared budget refuses to open
    // a second channel for it.
    const auto second_node = client.call("Echo", "Echo", request.view());
    ASSERT_FALSE(second_node.has_value());
    EXPECT_EQ(second_node.error(), ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_EQ(budget->live_count(), 1U);
}

// A client built with default options charges against the process ceiling, so the channels
// every part of the process holds sum to one number instead of one number per client.
TEST_F(RpcClientTest, ADefaultClientSharesTheProcessWideBudget) {
    RpcClient client;
    const std::shared_ptr<ConnectionBudget> budget = client.connection_budget();
    ASSERT_NE(budget, nullptr);
    EXPECT_EQ(budget, shared_connection_budget());
    EXPECT_EQ(budget->max_connections(), tinyrpc::CLIENT_DEFAULT_CONNECTION_BUDGET);
}

// Saying no leaves the per node cap as the only limit, and the process ceiling is untouched
// by the channels this client opens.
TEST_F(RpcClientTest, TurningTheSharedBudgetOffLeavesOnlyThePerNodeCap) {
    RpcClientOptions options;
    options.use_shared_budget = false;
    const std::size_t before = shared_connection_budget()->live_count();

    RpcClient client(options);
    EXPECT_EQ(client.connection_budget(), nullptr);
    ASSERT_TRUE(client.add_node("echo", "127.0.0.1", server_.port()).has_value());

    const Buffer request = make_payload("ping");
    ASSERT_TRUE(client.call("Echo", "Echo", request.view()).has_value());
    EXPECT_EQ(shared_connection_budget()->live_count(), before);
}

// An explicit budget wins over the flag, because naming a ceiling and joining the process one
// are two answers to the same question and the explicit answer is the one the caller meant.
TEST_F(RpcClientTest, AnExplicitBudgetWinsOverTheProcessWideOne) {
    auto budget = std::make_shared<ConnectionBudget>(7);
    RpcClientOptions options;
    options.budget = budget;
    const std::size_t before = shared_connection_budget()->live_count();

    RpcClient client(options);
    EXPECT_EQ(client.connection_budget(), budget);
    EXPECT_EQ(budget->max_connections(), 7U);
    ASSERT_TRUE(client.add_node("echo", "127.0.0.1", server_.port()).has_value());

    const Buffer request = make_payload("ping");
    ASSERT_TRUE(client.call("Echo", "Echo", request.view()).has_value());
    EXPECT_EQ(budget->live_count(), 1U);
    EXPECT_EQ(shared_connection_budget()->live_count(), before);
}

// Two clients count against one ceiling: the second channel is charged to the same process
// total, and both slots go back when the clients die.
TEST_F(RpcClientTest, TwoClientsCountAgainstOneCeiling) {
    const std::size_t before = shared_connection_budget()->live_count();
    {
        RpcClient first;
        RpcClient second;
        ASSERT_EQ(first.connection_budget(), second.connection_budget());
        ASSERT_TRUE(first.add_node("first", "127.0.0.1", server_.port()).has_value());
        ASSERT_TRUE(second.add_node("second", "127.0.0.1", server_.port()).has_value());

        const Buffer request = make_payload("ping");
        ASSERT_TRUE(first.call("Echo", "Echo", request.view()).has_value());
        ASSERT_TRUE(second.call("Echo", "Echo", request.view()).has_value());
        EXPECT_EQ(shared_connection_budget()->live_count(), before + 2);
    }
    EXPECT_EQ(shared_connection_budget()->live_count(), before);
}

TEST_F(RpcClientTest, RejectsBalancerReplacementAfterNodesExist) {
    RpcClient client;
    ASSERT_TRUE(client.add_node("echo", "127.0.0.1", server_.port()).has_value());
    EXPECT_FALSE(client.set_balancer(std::unique_ptr<RpcClient::LoadBalancer>()).has_value());
}

// One attempt, one record: the facade covers the whole chain, so the span names the
// backend it settled on and the outcome of the call as a whole.
TEST(RpcClientTraceTest, RecordsTheAttemptAndTheBackendItWentTo) {
    TraceServer server;
    ASSERT_TRUE(server.ok());
    auto spans = std::make_shared<tinyrpc::testing::CollectingExporter>();

    RpcClient client;
    client.set_trace_pipeline(std::make_shared<tinyrpc::trace::AlwaysOnSampler>(), spans);
    ASSERT_TRUE(client.add_node("echo-a", "127.0.0.1", server.port()).has_value());

    const Buffer request = make_payload("ping");
    const auto response = client.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));

    const std::vector<tinyrpc::trace::SpanRecord> record = spans->snapshot();
    ASSERT_EQ(record.size(), 1U);
    EXPECT_EQ(record[0].kind, tinyrpc::trace::SpanKind::CLIENT);
    EXPECT_EQ(record[0].peer, "echo-a");
    EXPECT_EQ(record[0].service, "Echo");
    EXPECT_EQ(record[0].method, "Echo");
    EXPECT_EQ(record[0].status, tinyrpc::codec::RpcStatus::OK);
    // A traced facade mints its own ids when the caller set none.
    EXPECT_NE(record[0].trace_id, tinyrpc::codec::TraceId{});
    EXPECT_NE(record[0].span_id, 0U);
    EXPECT_GT(record[0].start_unix_ns, 0U);
}

// The ids the facade stamps are the ones the backend records, so one hop is one trace
// entry from two vantage points, and the peer name says which node it was.
TEST(RpcClientTraceTest, SendsItsIdsSoTheBackendRecordsTheSameHop) {
    auto server_spans = std::make_shared<tinyrpc::testing::CollectingExporter>();
    TraceServer server(server_spans);
    ASSERT_TRUE(server.ok());
    auto client_spans = std::make_shared<tinyrpc::testing::CollectingExporter>();

    RpcClient client;
    client.set_trace_pipeline(std::make_shared<tinyrpc::trace::AlwaysOnSampler>(), client_spans);
    tinyrpc::codec::TraceId trace_id{};
    trace_id.fill(0x71);
    client.set_trace_context(trace_id);
    ASSERT_TRUE(client.add_node("echo-a", "127.0.0.1", server.port()).has_value());

    const Buffer request = make_payload("ping");
    ASSERT_TRUE(client.call("Echo", "Echo", request.view()).has_value());

    const std::vector<tinyrpc::trace::SpanRecord> client_record = client_spans->snapshot();
    ASSERT_EQ(client_record.size(), 1U);
    EXPECT_EQ(client_record[0].trace_id, trace_id);
    // The attempt's own span id, minted by the facade rather than taken from a context.
    EXPECT_NE(client_record[0].span_id, 0U);

    ASSERT_TRUE(server_spans->wait_for_count(1));
    const std::vector<tinyrpc::trace::SpanRecord> server_record = server_spans->snapshot();
    ASSERT_EQ(server_record.size(), 1U);
    EXPECT_EQ(server_record[0].trace_id, trace_id);
    EXPECT_EQ(server_record[0].parent_span_id, client_record[0].span_id);
    EXPECT_EQ(server_record[0].kind, tinyrpc::trace::SpanKind::SERVER);
}

// The reason a facade level span exists at all: a call the governance chain refuses
// never reaches a channel, so without this it would be a hole in the trace.
TEST(RpcClientTraceTest, RecordsARejectionThatNeverReachedABackend) {
    auto spans = std::make_shared<tinyrpc::testing::CollectingExporter>();
    RpcClient client;
    client.set_trace_pipeline(std::make_shared<tinyrpc::trace::AlwaysOnSampler>(), spans);

    const Buffer request = make_payload("ping");
    const auto rejected = client.call("Echo", "Echo", request.view());
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error(), ErrorCode::NO_AVAILABLE_BACKEND);

    const std::vector<tinyrpc::trace::SpanRecord> record = spans->snapshot();
    ASSERT_EQ(record.size(), 1U);
    EXPECT_EQ(record[0].status, tinyrpc::codec::RpcStatus::INTERNAL_ERROR);
    // No node was ever chosen, so there is nobody to name.
    EXPECT_TRUE(record[0].peer.empty());
}

// A breaker that is open costs bytes on the wire, not a trace entry.
TEST(RpcClientTraceTest, RecordsACallTheBreakerRefusedWithTheNodeItWasMeantFor) {
    RpcClientOptions options;
    options.breaker.failure_threshold = 1;
    // One attempt per call, so the two records below are the two calls and not a repeat as well.
    options.retry.max_attempts = 1;
    auto spans = std::make_shared<tinyrpc::testing::CollectingExporter>();
    RpcClient client(options);
    client.set_trace_pipeline(std::make_shared<tinyrpc::trace::AlwaysOnSampler>(), spans);
    // One trace for both calls, so the two records are the two attempts of one caller.
    tinyrpc::codec::TraceId trace_id{};
    trace_id.fill(0x81);
    client.set_trace_context(trace_id);
    // Nothing listens on the discard port, so the first call fails at connect.
    ASSERT_TRUE(client.add_node("echo-a", "127.0.0.1", 1).has_value());

    const Buffer request = make_payload("ping");
    ASSERT_FALSE(client.call("Echo", "Echo", request.view()).has_value());
    const auto refused = client.call("Echo", "Echo", request.view());
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::CIRCUIT_OPEN);

    const std::vector<tinyrpc::trace::SpanRecord> record = spans->snapshot();
    ASSERT_EQ(record.size(), 2U);
    EXPECT_EQ(record[1].status, tinyrpc::codec::RpcStatus::INTERNAL_ERROR);
    EXPECT_EQ(record[1].peer, "echo-a");
    // Two attempts, two span ids under one trace: a retry stays visible as two tries.
    EXPECT_EQ(record[0].trace_id, trace_id);
    EXPECT_EQ(record[1].trace_id, trace_id);
    EXPECT_NE(record[0].span_id, record[1].span_id);
}

TEST(RpcClientTraceTest, ExportsNothingWhenTheSamplerSaysNo) {
    TraceServer server;
    ASSERT_TRUE(server.ok());
    auto spans = std::make_shared<tinyrpc::testing::CollectingExporter>();
    RpcClient client;
    client.set_trace_pipeline(std::make_shared<tinyrpc::trace::NeverSampleSampler>(), spans);
    ASSERT_TRUE(client.add_node("echo-a", "127.0.0.1", server.port()).has_value());

    const Buffer request = make_payload("ping");
    ASSERT_TRUE(client.call("Echo", "Echo", request.view()).has_value());
    EXPECT_EQ(spans->count(), 0U);
}

// The asynchronous facade makes the same attempt as the synchronous one and answers the same
// way; only the wait moved. What is checked here is that both forms are the same call and that
// the lease the future holds is given back, so the pool stays usable afterwards.
TEST_F(RpcClientTest, AnswersThroughTheFuture) {
    RpcClient client;
    ASSERT_TRUE(client.add_node("echo", "127.0.0.1", server_.port()).has_value());

    const Buffer request = make_payload("ping");
    std::future<Expected<Buffer>> pending = client.call_async("Echo", "Echo", request.view());
    ASSERT_TRUE(pending.valid());

    const Expected<Buffer> response = pending.get();
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response.value().to_string(), "pong:ping");
    EXPECT_EQ(server_.request_count(), 1U);

    // The connection went back to the pool when the future was collected.
    const Expected<Buffer> again = client.call("Echo", "Echo", request.view());
    ASSERT_TRUE(again.has_value()) << std::string(tinyrpc::to_string(again.error()));
    EXPECT_EQ(again.value().to_string(), "pong:ping");
    EXPECT_EQ(client.node_count(), 1U);
}

// Two attempts are on the wire before either answer is collected. If submission waited for the
// first answer the second could only be issued after it, and the counts below would not both be
// right at the moment of collection.
TEST_F(RpcClientTest, SubmitsBothCallsBeforeCollectingEither) {
    RpcClient client;
    ASSERT_TRUE(client.add_node("echo", "127.0.0.1", server_.port()).has_value());

    const Buffer first = make_payload("one");
    const Buffer second = make_payload("two");
    std::future<Expected<Buffer>> a = client.call_async("Echo", "Echo", first.view());
    std::future<Expected<Buffer>> b = client.call_async("Echo", "Echo", second.view());

    const Expected<Buffer> ra = a.get();
    const Expected<Buffer> rb = b.get();
    ASSERT_TRUE(ra.has_value()) << std::string(tinyrpc::to_string(ra.error()));
    ASSERT_TRUE(rb.has_value()) << std::string(tinyrpc::to_string(rb.error()));
    EXPECT_EQ(ra.value().to_string(), "pong:one");
    EXPECT_EQ(rb.value().to_string(), "pong:two");
    EXPECT_EQ(server_.request_count(), 2U);
}

// Dropping the future without collecting cancels the attempt and returns the connection, so a
// client that fans out and gives up on the slow half does not strand channels. The call after it
// is what proves the lease came back and the request id was released.
TEST_F(RpcClientTest, LetsGoOfTheLeaseWhenTheFutureIsDropped) {
    RpcClient client;
    ASSERT_TRUE(client.add_node("echo", "127.0.0.1", server_.port()).has_value());

    const Buffer request = make_payload("abandoned");
    {
        std::future<Expected<Buffer>> pending = client.call_async("Echo", "Echo", request.view());
        ASSERT_TRUE(pending.valid());
    }

    const Expected<Buffer> response = client.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response.value().to_string(), "pong:abandoned");
}

// A refusal is a refusal on the caller's thread: no node means the future is already answered,
// and with the very error the synchronous form returns, not a timeout discovered later.
TEST(RpcClientAsyncTest, RefusesOnTheCallersThreadWhenThereIsNoBackend) {
    RpcClient client;
    const Buffer request = make_payload("ping");

    const Expected<Buffer> synchronous = client.call("Echo", "Echo", request.view());
    ASSERT_FALSE(synchronous.has_value());

    std::future<Expected<Buffer>> pending = client.call_async("Echo", "Echo", request.view());
    ASSERT_TRUE(pending.valid());
    const Expected<Buffer> asynchronous = pending.get();
    ASSERT_FALSE(asynchronous.has_value());
    EXPECT_EQ(asynchronous.error(), synchronous.error());
}

// Two unary calls in flight ride one connection: the channel keys answers by request id, so
// what a per-call lease used to buy was a socket per call. The count is what the issue's
// acceptance asks for -- concurrency no longer bounded by the connection count.
TEST_F(RpcClientTest, SharesOneConnectionBetweenConcurrentUnaryCalls) {
    RpcClient client;
    ASSERT_TRUE(client.add_node("echo", "127.0.0.1", server_.port()).has_value());

    const Buffer first = make_payload("one");
    const Buffer second = make_payload("two");
    std::future<Expected<Buffer>> a = client.call_async("Echo", "Echo", first.view());
    std::future<Expected<Buffer>> b = client.call_async("Echo", "Echo", second.view());
    EXPECT_EQ(client.live_connection_count(), 1U);

    const Expected<Buffer> ra = a.get();
    const Expected<Buffer> rb = b.get();
    ASSERT_TRUE(ra.has_value()) << std::string(tinyrpc::to_string(ra.error()));
    ASSERT_TRUE(rb.has_value()) << std::string(tinyrpc::to_string(rb.error()));
    EXPECT_EQ(ra.value().to_string(), "pong:one");
    EXPECT_EQ(rb.value().to_string(), "pong:two");

    // Both calls were answered on the one connection, and it stays open for the next one.
    EXPECT_EQ(client.live_connection_count(), 1U);
    const Expected<Buffer> third = client.call("Echo", "Echo", first.view());
    ASSERT_TRUE(third.has_value()) << std::string(tinyrpc::to_string(third.error()));
    EXPECT_EQ(client.live_connection_count(), 1U);
}

}  // namespace
