// The repeat the facade now makes, and the line it must not cross: a failure before the frame
// was whole on the socket can be tried again by anyone, one after it only by a call that said a
// repeat was safe. The assertions are on the attempts the exporter saw, because that is the only
// place the number of tries is visible -- the caller sees one answer either way.
//
// The "after the frame" case is produced by the edge policy rather than by a sleep: a request past
// the connection's rate is answered `RESOURCE_EXHAUSTED` after its frame was read, which is both
// deterministic and a real post-write failure, unlike a timeout -- that one spends the caller's
// whole budget, so nothing is left to repeat with.
#include "tinyrpc/rpc/rpc_client.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "collecting_exporter.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/governance/edge_policy.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/rpc/retry.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/trace/sampler.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::governance::EdgePolicy;
using tinyrpc::governance::EdgePolicyOptions;
using tinyrpc::rpc::CallOptions;
using tinyrpc::rpc::method_quota_key;
using tinyrpc::rpc::RetryBudget;
using tinyrpc::rpc::RetryBudgetPolicy;
using tinyrpc::rpc::RpcClient;
using tinyrpc::rpc::RpcClientOptions;
using tinyrpc::rpc::RpcServer;
using tinyrpc::testing::CollectingExporter;
using tinyrpc::trace::AlwaysOnSampler;
using tinyrpc::trace::SpanRecord;

// A port nothing listens on: one is bound, its number is read, and the listener is closed. The
// window in which something else could take it lasts as long as the test, which is the same
// window a caller sees when a backend goes away between two calls -- the case a repeat is for.
std::uint16_t dead_port() {
    DefaultReactor probe;
    RpcServer server(probe);
    (void)server.register_service(
        "Unused",
        [](std::string_view, tinyrpc::BufferView) -> Expected<Buffer> { return Buffer{}; });
    (void)probe.open();
    (void)server.start("127.0.0.1", 0);
    const std::uint16_t port = server.port();
    server.stop();
    return port;
}

// A dial to an address nothing listens on is not answered instantly on every platform. Windows
// reports the refusal about two seconds after the SYN went out -- measured 2.02 to 2.05 seconds on
// loopback -- where a Linux peer resets the connection at once. A budget shorter than that turns
// a refusal into a timeout, and a call that spends three attempts on refused addresses therefore
// needs a budget wide enough to hold all three.
constexpr std::uint32_t kRefusalLatencyMs = 3000;
constexpr std::uint32_t kDeadNodeCallTimeoutMs = 20000;

// Fast backoffs: the schedule is not the subject, only how many attempts it allows.
RpcClientOptions quick_retry(std::uint32_t attempts) {
    RpcClientOptions options;
    options.retry.max_attempts = attempts;
    options.retry.initial_backoff = std::chrono::milliseconds(1);
    options.retry.max_backoff = std::chrono::milliseconds(2);
    // Long enough for the platform's own verdict on a dead address to arrive and be counted as
    // the refusal it is, rather than as a connect timeout.
    options.pool.connect_timeout_ms = kRefusalLatencyMs;
    return options;
}

class RpcClientRetryTest : public ::testing::Test {
protected:
    void SetUp() override { ASSERT_TRUE(reactor_.open().has_value()); }

    void TearDown() override {
        // A handler still waiting would hold its worker, and stop() waits for the workers.
        release_blocked();
        client_.reset();
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        if (server_ != nullptr) {
            server_->stop();
        }
    }

    // A server whose handler counts what reached it.
    void start_server() {
        RpcServer::Options options;
        server_ = std::make_unique<RpcServer>(reactor_, std::move(options));
        ASSERT_TRUE(server_
                        ->register_service("Echo",
                                           [this](std::string_view method,
                                                  tinyrpc::BufferView request) -> Expected<Buffer> {
                                               if (method != "Echo") {
                                                   return ErrorCode::METHOD_NOT_FOUND;
                                               }
                                               ++ran_;
                                               Buffer response;
                                               response.append(request);
                                               return response;
                                           })
                        .has_value());
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    // The same server with an edge policy in force: a request past the connection's rate is
    // answered after its frame was read, which is the deterministic post-write failure these
    // cases need.
    void start_throttled_server(double requests_per_second, double burst) {
        EdgePolicyOptions policy_options;
        // A peer quota would refuse the second connection instead of the second request.
        policy_options.max_connections_per_peer = 0;
        policy_options.requests_per_second = requests_per_second;
        policy_options.request_burst = burst;
        policy_ = std::make_shared<EdgePolicy>(policy_options);
        RpcServer::Options options;
        options.edge_policy = policy_;
        server_ = std::make_unique<RpcServer>(reactor_, std::move(options));
        ASSERT_TRUE(server_
                        ->register_service("Echo",
                                           [this](std::string_view method,
                                                  tinyrpc::BufferView request) -> Expected<Buffer> {
                                               if (method != "Echo") {
                                                   return ErrorCode::METHOD_NOT_FOUND;
                                               }
                                               ++ran_;
                                               Buffer response;
                                               response.append(request);
                                               return response;
                                           })
                        .has_value());
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    // A server whose one method is closed by its quota, so every call is refused on capacity
    // after its frame was read -- the refusal that has something to say about waiting.
    void start_closed_method_server(std::uint32_t hint_ms) {
        RpcServer::Options options;
        options.use_method_quota = true;
        options.method_quota.limits.emplace(method_quota_key("Echo", "Echo"), 0);
        options.method_quota.retry_hint_ms = hint_ms;
        server_ = std::make_unique<RpcServer>(reactor_, std::move(options));
        ASSERT_TRUE(server_
                        ->register_service("Echo",
                                           [this](std::string_view method,
                                                  tinyrpc::BufferView request) -> Expected<Buffer> {
                                               if (method != "Echo") {
                                                   return ErrorCode::METHOD_NOT_FOUND;
                                               }
                                               ++ran_;
                                               Buffer response;
                                               response.append(request);
                                               return response;
                                           })
                        .has_value());
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    // A server whose one method waits in its handler until the test lets it go, so a call can be
    // held on a channel while a second caller asks for one.
    void start_blocking_server() {
        RpcServer::Options options;
        server_ = std::make_unique<RpcServer>(reactor_, std::move(options));
        ASSERT_TRUE(server_
                        ->register_service("Echo",
                                           [this](std::string_view method,
                                                  tinyrpc::BufferView request) -> Expected<Buffer> {
                                               if (method != "Echo") {
                                                   return ErrorCode::METHOD_NOT_FOUND;
                                               }
                                               std::unique_lock<std::mutex> lock(block_mutex_);
                                               ++ran_;
                                               block_cv_.notify_all();
                                               block_cv_.wait(lock, [this] { return released_; });
                                               Buffer response;
                                               response.append(request);
                                               return response;
                                           })
                        .has_value());
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    // Waits until a call is inside the handler, which is what makes the held channel a fact
    // rather than a race.
    bool wait_for_blocked() {
        std::unique_lock<std::mutex> lock(block_mutex_);
        return block_cv_.wait_for(lock, std::chrono::seconds(5),
                                  [this] { return ran_.load() > 0; });
    }

    void release_blocked() {
        {
            std::lock_guard<std::mutex> lock(block_mutex_);
            released_ = true;
        }
        block_cv_.notify_all();
    }

    void make_client(RpcClientOptions options) {
        client_ = std::make_unique<RpcClient>(options);
        spans_ = std::make_shared<CollectingExporter>();
        client_->set_trace_pipeline(std::make_shared<AlwaysOnSampler>(), spans_);
    }

    DefaultReactor reactor_;
    std::shared_ptr<EdgePolicy> policy_;
    std::unique_ptr<RpcServer> server_;
    std::unique_ptr<RpcClient> client_;
    std::shared_ptr<CollectingExporter> spans_;
    std::thread loop_;
    std::atomic<int> ran_{0};
    std::mutex block_mutex_;
    std::condition_variable block_cv_;
    bool released_ = false;
};

// A dial that failed wrote nothing, so nothing can have run: the repeat needs no declaration. The
// dead node is the only one in the pool, so every attempt is a fresh dial that fails the same way.
TEST_F(RpcClientRetryTest, ADialThatFailedRepeatsWithoutADeclaration) {
    make_client(quick_retry(3));
    ASSERT_TRUE(client_->add_node("gone", "127.0.0.1", dead_port()).has_value());

    const Buffer request;
    const Expected<Buffer> result =
        client_->call("Echo", "Echo", request.view(), kDeadNodeCallTimeoutMs);

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(spans_->count(), 3U) << "one attempt per try, all of them before any byte was sent";
}

// The same pool with one dead node and one live node answers every call: the dial that failed is
// repeated, selection puts the repeat on the node that is left, and the caller never sees it.
TEST_F(RpcClientRetryTest, AFailedDialMovesTheRepeatToAnotherNode) {
    start_server();
    make_client(quick_retry(2));
    ASSERT_TRUE(client_->add_node("gone", "127.0.0.1", dead_port()).has_value());
    ASSERT_TRUE(client_->add_node("live", "127.0.0.1", server_->port()).has_value());

    const Buffer request;
    for (int round = 0; round < 4; ++round) {
        const Expected<Buffer> result = client_->call("Echo", "Echo", request.view());
        ASSERT_TRUE(result.has_value()) << "round " << round;
    }
}

// The line the repeat must not cross. The request was read and answered with a status, so the
// handler may have run on a peer that an earlier attempt reached: the frame was written, and
// without a declaration that is the caller's failure, not a retry.
TEST_F(RpcClientRetryTest, ARefusalAfterTheFrameIsNotRepeatedWithoutADeclaration) {
    start_throttled_server(0.5, 1.0);
    make_client(quick_retry(3));
    ASSERT_TRUE(client_->add_node("live", "127.0.0.1", server_->port()).has_value());

    const Buffer request;
    ASSERT_TRUE(client_->call("Echo", "Echo", request.view()).has_value());
    const std::size_t before = spans_->count();

    const Expected<Buffer> refused = client_->call("Echo", "Echo", request.view());

    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_EQ(spans_->count() - before, 1U) << "the frame was on the wire, so the caller decides";
    EXPECT_EQ(ran_.load(), 1) << "only the request that was allowed reached the handler";
}

// Declaring the call repeatable is what lets the facade send it again after the frame went out.
TEST_F(RpcClientRetryTest, ADeclaredRepeatIsRepeatedAfterTheFrameWasWritten) {
    start_throttled_server(0.5, 1.0);
    make_client(quick_retry(3));
    ASSERT_TRUE(client_->add_node("live", "127.0.0.1", server_->port()).has_value());

    const Buffer request;
    ASSERT_TRUE(client_->call("Echo", "Echo", request.view()).has_value());
    const std::size_t before = spans_->count();

    CallOptions declared;
    declared.repeatable = true;
    const Expected<Buffer> refused = client_->call("Echo", "Echo", request.view(), declared);

    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_EQ(spans_->count() - before, 3U) << "every attempt is its own span";
    // The refused attempts never reached a handler, so the one allowed call is still the only one
    // that ran: a repeat of a refused request is refused again, and that is what the caller gets.
    EXPECT_EQ(ran_.load(), 1);
}

// A refusal knows when the capacity comes back, and says so on the wire. That wait is a floor
// under the facade's own backoff: the schedule it was configured with is one millisecond here,
// and the answer holds it to the four hundred the operator named -- a caller that repeated at
// its own pace would spend its attempts inside the window the refusal described.
TEST_F(RpcClientRetryTest, TheRefusalsSuggestedWaitIsAFloorUnderTheBackoff) {
    start_closed_method_server(400);
    make_client(quick_retry(2));
    ASSERT_TRUE(client_->add_node("live", "127.0.0.1", server_->port()).has_value());

    const Buffer request;
    CallOptions declared;
    declared.repeatable = true;
    const auto started = std::chrono::steady_clock::now();
    const Expected<Buffer> refused = client_->call("Echo", "Echo", request.view(), declared);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);

    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_EQ(spans_->count(), 2U) << "the second attempt happened, and it waited to be allowed";
    EXPECT_GE(elapsed.count(), 300) << "the one millisecond backoff was held to the server's wait";
    EXPECT_EQ(ran_.load(), 0) << "the method is closed, so nothing reached the handler";
}

// The attempts of one call share a trace and differ in span id: a retried call reads as several
// hops of one request, not as several requests.
TEST_F(RpcClientRetryTest, TheAttemptsShareOneTrace) {
    make_client(quick_retry(2));
    ASSERT_TRUE(client_->add_node("gone", "127.0.0.1", dead_port()).has_value());

    const Buffer request;
    (void)client_->call("Echo", "Echo", request.view());

    const std::vector<SpanRecord> records = spans_->snapshot();
    ASSERT_EQ(records.size(), 2U);
    EXPECT_EQ(records[0].trace_id, records[1].trace_id);
    EXPECT_NE(records[0].span_id, records[1].span_id);
}

// A budget with one token pays for one repeat, whatever the policy allows: a client that is
// failing everywhere stops amplifying it.
TEST_F(RpcClientRetryTest, TheBudgetBoundsTheRepeats) {
    RpcClientOptions options = quick_retry(5);
    RetryBudgetPolicy budget_policy;
    budget_policy.max_tokens = 1;
    budget_policy.floor_percent = 0;
    options.retry_budget = std::make_shared<RetryBudget>(budget_policy);
    make_client(options);
    ASSERT_TRUE(client_->add_node("gone", "127.0.0.1", dead_port()).has_value());

    const Buffer request;
    (void)client_->call("Echo", "Echo", request.view());

    EXPECT_EQ(spans_->count(), 2U) << "one attempt, one paid repeat, then the budget is spent";
}

// One attempt is what a client that does not want a repeat asks for.
TEST_F(RpcClientRetryTest, OneAttemptTurnsTheRepeatOff) {
    make_client(quick_retry(1));
    ASSERT_TRUE(client_->add_node("gone", "127.0.0.1", dead_port()).has_value());

    const Buffer request;
    const Expected<Buffer> result = client_->call("Echo", "Echo", request.view());

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(spans_->count(), 1U);
}

// The asynchronous path is the same promise, so it repeats on the same terms: the request never
// left this process, and the collector -- not the caller -- runs the attempts it earned.
TEST_F(RpcClientRetryTest, AnAsyncCallRepeatsADialThatFailed) {
    make_client(quick_retry(3));
    ASSERT_TRUE(client_->add_node("gone", "127.0.0.1", dead_port()).has_value());

    const Buffer request;
    const Expected<Buffer> result =
        client_->call_async("Echo", "Echo", request.view(), kDeadNodeCallTimeoutMs).get();

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(spans_->count(), 3U) << "the collector makes the same attempts the call would";
}

// And the repeat moves to the node that is left, exactly as it does for a call that waited.
TEST_F(RpcClientRetryTest, AnAsyncRepeatLandsOnTheNodeThatIsLeft) {
    start_server();
    make_client(quick_retry(3));
    ASSERT_TRUE(client_->add_node("gone", "127.0.0.1", dead_port()).has_value());
    ASSERT_TRUE(client_->add_node("live", "127.0.0.1", server_->port()).has_value());

    const Buffer request;
    for (int round = 0; round < 4; ++round) {
        const Expected<Buffer> result = client_->call_async("Echo", "Echo", request.view()).get();
        ASSERT_TRUE(result.has_value()) << "round " << round;
    }
}

// The line is the same one: a frame that was read and answered with a status is not repeated
// unless the call said a repeat was safe.
TEST_F(RpcClientRetryTest, AnAsyncRepeatAfterTheFrameIsTheCallersToLicense) {
    start_throttled_server(0.5, 1.0);
    make_client(quick_retry(3));
    ASSERT_TRUE(client_->add_node("live", "127.0.0.1", server_->port()).has_value());

    const Buffer request;
    ASSERT_TRUE(client_->call("Echo", "Echo", request.view()).has_value());
    const std::size_t before = spans_->count();

    const Expected<Buffer> refused = client_->call_async("Echo", "Echo", request.view()).get();
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_EQ(spans_->count(), before + 1U) << "no declaration, no repeat";

    CallOptions declared;
    declared.repeatable = true;
    const Expected<Buffer> repeated =
        client_->call_async("Echo", "Echo", request.view(), declared).get();
    ASSERT_FALSE(repeated.has_value());
    EXPECT_EQ(spans_->count(), before + 4U) << "the declaration licenses the attempts";
}

// What the facade kept the request for: a repeat cannot read the caller's buffer, which is free
// as soon as call_async returned, so the bytes it sends are the copy it took.
TEST_F(RpcClientRetryTest, AnAsyncRepeatSendsTheBytesItKept) {
    start_server();
    make_client(quick_retry(3));
    ASSERT_TRUE(client_->add_node("gone", "127.0.0.1", dead_port()).has_value());
    ASSERT_TRUE(client_->add_node("live", "127.0.0.1", server_->port()).has_value());

    const std::string expected("the original bytes");
    Buffer source;
    source.append(tinyrpc::BufferView(expected));
    std::future<Expected<Buffer>> answer = client_->call_async("Echo", "Echo", source.view());
    source.clear();
    source.append(tinyrpc::BufferView(std::string_view("overwritten")));

    const Expected<Buffer> result = answer.get();
    ASSERT_TRUE(result.has_value());
    const tinyrpc::BufferView reply = result.value().view();
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(reply.data()), reply.size()), expected);
}

// The number of tries is a fact about the client, not something to infer from the answer: a call
// that spent three attempts reads as three, and scraping twice does not count them twice.
TEST_F(RpcClientRetryTest, PublishesTheAttemptsItTook) {
    make_client(quick_retry(3));
    ASSERT_TRUE(client_->add_node("gone", "127.0.0.1", dead_port()).has_value());

    const Buffer request;
    (void)client_->call("Echo", "Echo", request.view(), kDeadNodeCallTimeoutMs);

    tinyrpc::metrics::Registry registry;
    client_->publish_metrics(registry);
    EXPECT_EQ(registry.counter("tinyrpc_rpc_client_attempts_total"), 3U);
    client_->publish_metrics(registry);
    EXPECT_EQ(registry.counter("tinyrpc_rpc_client_attempts_total"), 3U)
        << "the registry takes deltas, so a second scrape of the same totals adds nothing";
}

// A call the budget stopped is the one an operator cannot see from the answer alone: it looks
// exactly like a call that never retried. Both numbers together tell the two apart.
TEST_F(RpcClientRetryTest, PublishesTheRepeatsTheBudgetRefused) {
    RpcClientOptions options = quick_retry(5);
    RetryBudgetPolicy budget_policy;
    budget_policy.max_tokens = 1;
    budget_policy.floor_percent = 0;
    options.retry_budget = std::make_shared<RetryBudget>(budget_policy);
    make_client(options);
    ASSERT_TRUE(client_->add_node("gone", "127.0.0.1", dead_port()).has_value());

    const Buffer request;
    (void)client_->call("Echo", "Echo", request.view(), kDeadNodeCallTimeoutMs);

    tinyrpc::metrics::Registry registry;
    client_->publish_metrics(registry);
    EXPECT_EQ(registry.counter("tinyrpc_rpc_client_attempts_total"), 2U);
    EXPECT_EQ(registry.counter("tinyrpc_rpc_client_retry_budget_exhausted_total"), 1U)
        << "the repeat the drained budget refused is the last thing that happened";
}

// The asynchronous first try leaves the caller's thread before the future exists, so it is part
// of the total even when nobody ever collects -- the attempt was made either way.
TEST_F(RpcClientRetryTest, CountsTheAsyncFirstTryBeforeItIsCollected) {
    make_client(quick_retry(1));
    ASSERT_TRUE(client_->add_node("gone", "127.0.0.1", dead_port()).has_value());

    const Buffer request;
    auto pending = client_->call_async("Echo", "Echo", request.view());

    tinyrpc::metrics::Registry registry;
    client_->publish_metrics(registry);
    EXPECT_EQ(registry.counter("tinyrpc_rpc_client_attempts_total"), 1U);
    (void)pending.get();
}

// The ceiling is one object for the whole process, so a refusal on its own does not say which
// node spent it -- and "raise the budget, or look at one backend" is the decision it has to
// support. The client publishes the refusals each of its own nodes took, labelled with the name
// the caller used, which is the only reading that names the node.
TEST_F(RpcClientRetryTest, PublishesTheNodeTheConnectionBudgetRefused) {
    start_blocking_server();
    auto budget = std::make_shared<tinyrpc::rpc::ConnectionBudget>(1);

    RpcClientOptions holder_options;
    holder_options.budget = budget;
    holder_options.pool.request_timeout_ms = 5000;
    RpcClient holder(holder_options);
    ASSERT_TRUE(holder.add_node("held", "127.0.0.1", server_->port()).has_value());

    const Buffer request;
    std::future<Expected<Buffer>> pending = holder.call_async("Echo", "Echo", request.view());
    ASSERT_TRUE(wait_for_blocked()) << "the first call never reached the handler";

    RpcClientOptions refused_options;
    refused_options.budget = budget;
    refused_options.retry.max_attempts = 1;
    RpcClient refused(refused_options);
    ASSERT_TRUE(refused.add_node("waiting", "127.0.0.1", server_->port()).has_value());

    const Expected<Buffer> answer = refused.call("Echo", "Echo", request.view());
    ASSERT_FALSE(answer.has_value()) << "the only channel in the process is someone else's";
    EXPECT_EQ(answer.error(), ErrorCode::RESOURCE_EXHAUSTED);

    tinyrpc::metrics::Registry registry;
    refused.publish_metrics(registry);
    const std::string text = registry.render();
    EXPECT_NE(text.find("tinyrpc_rpc_client_connection_budget_refused_total{node=\"waiting\"} 1"),
              std::string::npos)
        << text;
    EXPECT_EQ(registry.counter("tinyrpc_rpc_client_connection_budget_refused_total"), 0U)
        << "the series is per node, never an unnamed total";
    EXPECT_EQ(refused.connection_budget(), budget)
        << "the client that was refused is the one that shares the ceiling";

    release_blocked();
    ASSERT_TRUE(pending.get().has_value());
}

}  // namespace
