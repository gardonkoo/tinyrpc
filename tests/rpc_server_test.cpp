#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"

#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/net/epoll_reactor.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::EpollReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::rpc::RpcChannel;
using tinyrpc::rpc::RpcServer;

class RpcServerTest : public ::testing::Test {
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

    EpollReactor reactor_;
    RpcServer server_{reactor_};
    std::thread loop_;
};

TEST_F(RpcServerTest, CallsEchoOverFrames) {
    RpcChannel channel("127.0.0.1", server_.port(), 2000);
    Buffer request;
    request.append(std::string_view("ping"));
    const auto response = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response.value().to_string(), "pong:ping");
    EXPECT_EQ(server_.request_count(), 1U);
    EXPECT_TRUE(channel.connected());
}

TEST_F(RpcServerTest, PublishesCountersToMetricsRegistry) {
    tinyrpc::metrics::Registry registry;
    server_.set_metrics(&registry);
    RpcChannel channel("127.0.0.1", server_.port(), 2000);
    Buffer request;
    request.append(std::string_view("ping"));
    const auto response = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value());
    const auto missing = channel.call("Echo", "Missing", request.view());
    ASSERT_FALSE(missing.has_value());
    (void)channel.call("Missing", "Echo", request.view());

    const std::string endpoint = "127.0.0.1:" + std::to_string(server_.port());
    const std::string rendered = registry.render();
    EXPECT_NE(rendered.find("tinyrpc_rpc_requests_total{endpoint=\"" + endpoint + "\"} 3"),
              std::string::npos);
    EXPECT_NE(rendered.find("tinyrpc_rpc_failures_total{endpoint=\"" + endpoint + "\"} 2"),
              std::string::npos);

    // Per (service, method) series, one status counter per outcome, and a
    // handler latency histogram that observed exactly the three calls.
    EXPECT_NE(
        rendered.find("tinyrpc_rpc_method_requests_total{method=\"Echo\",service=\"Echo\"} 1"),
        std::string::npos);
    EXPECT_NE(
        rendered.find("tinyrpc_rpc_method_requests_total{method=\"Missing\",service=\"Echo\"} 1"),
        std::string::npos);
    // Every request counter slices by listening endpoint, so two servers in one
    // process can be told apart after a scrape is aggregated.
    EXPECT_NE(
        rendered.find("tinyrpc_rpc_status_total{endpoint=\"" + endpoint + "\",status=\"ok\"} 1"),
        std::string::npos);
    EXPECT_NE(rendered.find("tinyrpc_rpc_status_total{endpoint=\"" + endpoint +
                            "\",status=\"method_not_found\"} 1"),
              std::string::npos);
    EXPECT_NE(rendered.find("tinyrpc_rpc_status_total{endpoint=\"" + endpoint +
                            "\",status=\"service_not_found\"} 1"),
              std::string::npos);
    EXPECT_NE(rendered.find("# TYPE tinyrpc_rpc_handler_seconds histogram"), std::string::npos);
    EXPECT_NE(
        rendered.find("tinyrpc_rpc_handler_seconds_count{method=\"Echo\",service=\"Echo\"} 1"),
        std::string::npos);
    EXPECT_NE(rendered.find("tinyrpc_rpc_handler_seconds_bucket{method=\"Echo\",service=\"Echo\","
                            "le=\"+Inf\"} 1"),
              std::string::npos);

    // Per endpoint latency without the method label: two calls reached a handler
    // (Echo/Echo and Echo/Missing), the third never found the service.
    EXPECT_NE(rendered.find("# TYPE tinyrpc_rpc_endpoint_handler_seconds histogram"),
              std::string::npos);
    EXPECT_NE(rendered.find("tinyrpc_rpc_endpoint_handler_seconds_count{endpoint=\"" + endpoint +
                            "\"} 2"),
              std::string::npos);

    // A peer controlled service name never becomes a label value, so junk
    // requests cannot grow the registry.
    EXPECT_EQ(rendered.find("service=\"Missing\""), std::string::npos);

    server_.publish_metrics(registry);
    const std::string gauges = registry.render();
    EXPECT_NE(gauges.find("tinyrpc_server_reactors 1"), std::string::npos);
    EXPECT_NE(gauges.find("tinyrpc_server_services 1"), std::string::npos);
    EXPECT_NE(
        gauges.find("tinyrpc_server_endpoint_active_connections{endpoint=\"" + endpoint + "\"}"),
        std::string::npos);
}

TEST_F(RpcServerTest, ReportsUnknownMethod) {
    RpcChannel channel("127.0.0.1", server_.port(), 2000);
    const Buffer request;
    const auto response = channel.call("Echo", "Missing", request.view());
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::METHOD_NOT_FOUND);
    EXPECT_EQ(server_.failure_count(), 1U);
}

TEST_F(RpcServerTest, ReportsUnknownService) {
    RpcChannel channel("127.0.0.1", server_.port(), 2000);
    const Buffer request;
    const auto response = channel.call("Missing", "Echo", request.view());
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::SERVICE_NOT_FOUND);
}

TEST_F(RpcServerTest, RejectsDuplicateAndInvalidRegistrations) {
    const auto duplicate = server_.register_service(
        "Echo", [](std::string_view, tinyrpc::BufferView) -> Expected<Buffer> { return Buffer{}; });
    ASSERT_FALSE(duplicate.has_value());
    EXPECT_EQ(duplicate.error(), ErrorCode::ALREADY_EXISTS);

    const auto empty_name = server_.register_service(
        "", [](std::string_view, tinyrpc::BufferView) -> Expected<Buffer> { return Buffer{}; });
    ASSERT_FALSE(empty_name.has_value());
    EXPECT_EQ(empty_name.error(), ErrorCode::INVALID_ARGUMENT);

    const auto empty_handler = server_.register_service("Broken", RpcServer::Handler{});
    ASSERT_FALSE(empty_handler.has_value());
    EXPECT_EQ(empty_handler.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST_F(RpcServerTest, ReconnectsAfterChannelClose) {
    RpcChannel channel("127.0.0.1", server_.port(), 2000);
    Buffer request;
    request.append(std::string_view("a"));
    ASSERT_TRUE(channel.call("Echo", "Echo", request.view()).has_value());
    channel.close();
    EXPECT_FALSE(channel.connected());

    Buffer request_again;
    request_again.append(std::string_view("b"));
    const auto response = channel.call("Echo", "Echo", request_again.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response.value().to_string(), "pong:b");
    EXPECT_EQ(server_.request_count(), 2U);
}

// A payload that spans more than one read chunk: the connection buffer has to
// keep growing once it is full, and the response comes back in one piece.
TEST_F(RpcServerTest, EchoesAPayloadLargerThanTheReadChunk) {
    RpcChannel channel("127.0.0.1", server_.port(), 2000);
    const std::string payload(3 * tinyrpc::CONNECTION_READ_BUFFER_SIZE, 'x');
    Buffer request;
    request.append(std::string_view(payload));
    const auto response = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response.value().size(), payload.size() + 5U);
    EXPECT_EQ(response.value().view().first(5).as_string_view(), "pong:");
}

// The reactors of an owned pool share one listener, so they report the same
// endpoint label, and the series they resolve is the one for the bound port.
TEST(RpcServerOwnedPoolTest, LabelsReactorPoolWithTheBoundEndpoint) {
    auto echo = [](std::string_view method, tinyrpc::BufferView request) -> Expected<Buffer> {
        if (method != "Echo") {
            return ErrorCode::METHOD_NOT_FOUND;
        }
        Buffer response;
        response.append(request);
        return response;
    };
    RpcServer server(2);
    ASSERT_TRUE(server.register_service("Echo", echo).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    tinyrpc::metrics::Registry registry;
    server.set_metrics(&registry);
    {
        RpcChannel channel("127.0.0.1", server.port(), 2000);
        Buffer request;
        request.append(std::string_view("ping"));
        const auto response = channel.call("Echo", "Echo", request.view());
        ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    }

    const std::string endpoint = "127.0.0.1:" + std::to_string(server.port());
    const std::string rendered = registry.render();
    const std::string series = "tinyrpc_rpc_requests_total{endpoint=\"" + endpoint + "\"} 1";
    ASSERT_NE(rendered.find(series), std::string::npos);
    // One series, not one per reactor: the label is the listener, not the thread.
    const std::size_t first = rendered.find("tinyrpc_rpc_requests_total{");
    EXPECT_EQ(rendered.find("tinyrpc_rpc_requests_total{", first + 1), std::string::npos);
    server.stop();
}

// Async services run on the worker pool and answer through the request context.
// The reactor keeps accepting and decoding while a handler is busy.
class RpcServerAsyncTest : public ::testing::Test {
protected:
    void SetUp() override {
        RpcServer::Options options;
        options.worker_count = 2;
        server_ = std::make_unique<RpcServer>(reactor_, options);
        ASSERT_TRUE(reactor_.open().has_value());
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_->stop();
    }

    void run() {
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    EpollReactor reactor_;
    std::unique_ptr<RpcServer> server_;
    std::thread loop_;
};

TEST_F(RpcServerAsyncTest, AnswersFromAWorkerThread) {
    std::atomic<bool> ran_off_the_calling_thread{false};
    const auto loop_thread = std::this_thread::get_id();
    const Expected<void> registered = server_->register_async_service(
        "Echo", [&ran_off_the_calling_thread, loop_thread](RpcServer::RequestContext context,
                                                           Buffer request) {
            ran_off_the_calling_thread.store(std::this_thread::get_id() != loop_thread,
                                             std::memory_order_relaxed);
            Buffer response;
            response.append(std::string_view("async:"));
            response.append(request.view());
            response.append(std::string_view(":"));
            response.append(context.method());
            context.reply(std::move(response));
        });
    ASSERT_TRUE(registered.has_value());
    run();

    RpcChannel channel("127.0.0.1", server_->port(), 2000);
    Buffer request;
    request.append(std::string_view("hello"));
    const auto response = channel.call("Echo", "Ping", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response.value().to_string(), "async:hello:Ping");
    EXPECT_TRUE(ran_off_the_calling_thread.load(std::memory_order_relaxed));
    EXPECT_EQ(server_->request_count(), 1U);
    EXPECT_EQ(server_->failure_count(), 0U);
    // The counter is decremented on the reactor thread after the frame is
    // written, so the caller can read its reply before the window closes. Wait
    // for it instead of depending on which side wins that race.
    for (int spin = 0; spin < 200 && server_->inflight_requests() != 0; ++spin) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(server_->inflight_requests(), 0U);
}

// A handler that answers from both its success and its error path must not put
// two frames on the wire for one request, otherwise the next call on the same
// connection reads a reply that belongs to the previous one.
TEST_F(RpcServerAsyncTest, IgnoresASecondReply) {
    std::atomic<int> replies{0};
    ASSERT_TRUE(server_
                    ->register_async_service("Twice",
                                             [&replies](RpcServer::RequestContext context, Buffer) {
                                                 Buffer first;
                                                 first.append(std::string_view("first"));
                                                 context.reply(std::move(first));
                                                 replies.fetch_add(1, std::memory_order_relaxed);
                                                 Buffer second;
                                                 second.append(std::string_view("second"));
                                                 context.reply(std::move(second));
                                             })
                    .has_value());
    run();

    RpcChannel channel("127.0.0.1", server_->port(), 2000);
    const Buffer request;
    const auto first = channel.call("Twice", "Any", request.view());
    ASSERT_TRUE(first.has_value()) << std::string(tinyrpc::to_string(first.error()));
    EXPECT_EQ(first.value().to_string(), "first");
    EXPECT_EQ(replies.load(std::memory_order_relaxed), 1);

    const auto second = channel.call("Twice", "Any", request.view());
    ASSERT_TRUE(second.has_value()) << std::string(tinyrpc::to_string(second.error()));
    EXPECT_EQ(second.value().to_string(), "first");
    EXPECT_EQ(server_->request_count(), 2U);
}

TEST_F(RpcServerAsyncTest, PropagatesHandlerErrors) {
    ASSERT_TRUE(server_
                    ->register_async_service("Broken",
                                             [](RpcServer::RequestContext context, Buffer) {
                                                 context.reply(
                                                     Expected<Buffer>(ErrorCode::INTERNAL_ERROR));
                                             })
                    .has_value());
    run();

    RpcChannel channel("127.0.0.1", server_->port(), 2000);
    const Buffer request;
    const auto response = channel.call("Broken", "Any", request.view());
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(server_->failure_count(), 1U);
}

// Graceful shutdown waits for the request that is inside a handler, so the reply
// still leaves through a reactor that has not been torn down yet.
TEST_F(RpcServerAsyncTest, ShutdownWaitsForAnAsyncReply) {
    ASSERT_TRUE(server_
                    ->register_async_service("Slow",
                                             [](RpcServer::RequestContext context, Buffer request) {
                                                 std::this_thread::sleep_for(
                                                     std::chrono::milliseconds(200));
                                                 context.reply(Buffer(request));
                                             })
                    .has_value());
    run();

    RpcChannel channel("127.0.0.1", server_->port(), 2000);
    Buffer request;
    request.append(std::string_view("late"));
    Expected<Buffer> result = ErrorCode::INTERNAL_ERROR;
    std::thread caller(
        [&channel, &request, &result] { result = channel.call("Slow", "Any", request.view()); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    server_->shutdown(std::chrono::milliseconds(3000));
    caller.join();

    ASSERT_TRUE(result.has_value()) << std::string(tinyrpc::to_string(result.error()));
    EXPECT_EQ(result.value().to_string(), "late");
}

// The async path reports two histograms, so a scrape can tell a saturated pool
// (queueing grows) from slow handlers (service time grows).
TEST_F(RpcServerAsyncTest, SplitsQueueingFromHandlerTime) {
    ASSERT_TRUE(
        server_
            ->register_async_service("Echo", [](RpcServer::RequestContext context,
                                                Buffer request) { context.reply(Buffer(request)); })
            .has_value());
    run();

    tinyrpc::metrics::Registry registry;
    server_->set_metrics(&registry);

    RpcChannel channel("127.0.0.1", server_->port(), 2000);
    Buffer request;
    request.append(std::string_view("hello"));
    const auto response = channel.call("Echo", "Ping", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));

    // The reply reaches the caller before the completion records its metrics, but
    // the window closes after them, so waiting for it makes the scrape below
    // deterministic.
    for (int spin = 0; spin < 200 && server_->inflight_requests() != 0; ++spin) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(server_->inflight_requests(), 0U);
    const std::string endpoint = "127.0.0.1:" + std::to_string(server_->port());
    const std::string rendered = registry.render();
    server_->set_metrics(nullptr);
    // Join the reactor before the registry dies: the completion records the
    // sample from that thread, and only the join orders those writes before the
    // destructor of the registry that owns the series.
    reactor_.stop();
    if (loop_.joinable()) {
        loop_.join();
    }

    EXPECT_NE(rendered.find("# TYPE tinyrpc_rpc_queue_seconds histogram"), std::string::npos);
    EXPECT_NE(rendered.find("tinyrpc_rpc_queue_seconds_count{endpoint=\"" + endpoint + "\"} 1"),
              std::string::npos);
    EXPECT_NE(rendered.find("tinyrpc_rpc_queue_seconds_bucket{endpoint=\"" + endpoint +
                            "\",le=\"+Inf\"} 1"),
              std::string::npos);
    // Handler time excludes the wait for a worker, and one call is still one
    // sample there.
    EXPECT_NE(rendered.find("tinyrpc_rpc_endpoint_handler_seconds_count{endpoint=\"" + endpoint +
                            "\"} 1"),
              std::string::npos);
}

TEST(RpcServerAsyncRegistrationTest, RequiresWorkerThreads) {
    EpollReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer server(reactor);
    const auto registered = server.register_async_service(
        "Echo", [](RpcServer::RequestContext context, Buffer) { context.reply(Buffer{}); });
    ASSERT_FALSE(registered.has_value());
    EXPECT_EQ(registered.error(), ErrorCode::INVALID_ARGUMENT);

    const auto empty_handler = server.register_async_service("Echo", RpcServer::AsyncHandler{});
    ASSERT_FALSE(empty_handler.has_value());
    EXPECT_EQ(empty_handler.error(), ErrorCode::INVALID_ARGUMENT);
}

}  // namespace
