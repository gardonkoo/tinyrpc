#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"

#include <sys/socket.h>
#include <sys/types.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/net/epoll_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/trace/exporter.hpp"
#include "tinyrpc/trace/sampler.hpp"
#include "tinyrpc/trace/span.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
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
    // reply() only posts the answer to the reactor, so the client can be served
    // before the handler has walked on to this counter. Wait for it with a bound
    // instead of assuming the handler thread is ahead of the socket; the second
    // reply is dropped by the reply-once gate and never adds to the count.
    for (int spin = 0; spin < 2000 && replies.load(std::memory_order_relaxed) == 0; ++spin) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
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

// Reads one complete frame off a non blocking client socket, or gives up. A
// socket with nothing pending reports a short read, so the loop retries until
// the deadline instead of distinguishing errno values.
bool read_frame(int fd, tinyrpc::codec::FrameHeader& header, std::string& payload) {
    Buffer incoming;
    std::uint8_t chunk[1024];
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto decoded = tinyrpc::codec::decode_frame(incoming.view());
        if (decoded.has_value()) {
            header = decoded->header;
            payload = std::string(decoded->payload.as_string_view());
            return true;
        }
        if (decoded.error() != ErrorCode::TRUNCATED) {
            return false;
        }
        const ssize_t received = ::recv(fd, chunk, sizeof(chunk), 0);
        if (received > 0) {
            incoming.append(chunk, static_cast<std::size_t>(received));
            continue;
        }
        if (received == 0) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

Buffer encode_ping(std::uint64_t request_id, tinyrpc::codec::ProtocolVersionRange range) {
    std::uint8_t payload[tinyrpc::RPC_PING_PAYLOAD_SIZE];
    tinyrpc::codec::encode_version_range(range, payload);
    tinyrpc::codec::FrameHeader header;
    header.type = tinyrpc::codec::MessageType::PING;
    header.request_id = request_id;
    Buffer encoded;
    const auto result = tinyrpc::codec::encode_frame(header, BufferView{}, BufferView{},
                                                     BufferView(payload, sizeof(payload)), encoded);
    (void)result;
    return encoded;
}

// One unary request carrying the metadata block a version 2 caller sends, so the
// server's deadline handling runs over a real socket instead of on a hand built
// frame.
Buffer encode_request_with_deadline(const char* service, std::uint64_t request_id,
                                    std::uint64_t deadline_unix_ms) {
    tinyrpc::codec::FrameMetadata metadata;
    metadata.deadline_unix_ms = deadline_unix_ms;
    tinyrpc::codec::FrameHeader header;
    header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
    header.request_id = request_id;
    Buffer encoded;
    const auto result = tinyrpc::codec::encode_frame(
        header, metadata, BufferView(service), BufferView("Echo"), BufferView("hello"), encoded);
    (void)result;
    return encoded;
}

std::uint64_t now_unix_ms() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
}

// A PING is answered on the reactor thread before any routing happens, so a
// client can learn the server's protocol range without touching the request
// path or the request metrics.
TEST(RpcServerPingTest, AnswersWithItsOwnRange) {
    EpollReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer server(reactor);
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(client.has_value());
    const Buffer ping = encode_ping(7, {1, 1});
    ASSERT_EQ(::send(client->get(), ping.data(), ping.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(ping.size()));

    tinyrpc::codec::FrameHeader header;
    std::string payload;
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.type, tinyrpc::codec::MessageType::PING);
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::OK);
    EXPECT_EQ(header.request_id, 7U);

    const auto remote = tinyrpc::codec::decode_version_range(BufferView(payload));
    ASSERT_TRUE(remote.has_value()) << std::string(tinyrpc::to_string(remote.error()));
    EXPECT_EQ(remote->min, tinyrpc::RPC_PROTOCOL_VERSION_MIN);
    EXPECT_EQ(remote->max, tinyrpc::RPC_PROTOCOL_VERSION_MAX);
    // A PING is not a request: it must not move the request counters.
    EXPECT_EQ(server.request_count(), 0U);

    client->reset();
    reactor.stop();
    loop.join();
    server.stop();
}

// A peer that speaks no common version still gets an answer, so it can report
// what the server supports instead of guessing at a closed socket.
TEST(RpcServerPingTest, RejectsAnIncompatibleRange) {
    EpollReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer server(reactor);
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(client.has_value());
    // Above the server's range, derived from the constants so that raising the
    // supported range cannot silently turn this into an overlapping offer.
    const auto above = static_cast<std::uint16_t>(tinyrpc::RPC_PROTOCOL_VERSION_MAX + 1);
    const Buffer ping = encode_ping(11, {above, static_cast<std::uint16_t>(above + 1)});
    ASSERT_EQ(::send(client->get(), ping.data(), ping.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(ping.size()));

    tinyrpc::codec::FrameHeader header;
    std::string payload;
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.type, tinyrpc::codec::MessageType::PING);
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::NOT_SUPPORTED);
    EXPECT_EQ(header.request_id, 11U);

    const auto remote = tinyrpc::codec::decode_version_range(BufferView(payload));
    ASSERT_TRUE(remote.has_value()) << std::string(tinyrpc::to_string(remote.error()));
    EXPECT_EQ(remote->max, tinyrpc::RPC_PROTOCOL_VERSION_MAX);

    client->reset();
    reactor.stop();
    loop.join();
    server.stop();
}

// The channel negotiates once per connection, before the first request, and
// exposes the result.
TEST(RpcServerPingTest, ChannelNegotiatesOnTheFirstCall) {
    RpcServer server(2);
    const auto echo = [](std::string_view, BufferView request) -> Expected<Buffer> {
        Buffer response;
        response.append(request);
        return response;
    };
    ASSERT_TRUE(server.register_service("Echo", echo).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    RpcChannel channel("127.0.0.1", server.port(), 2000);
    EXPECT_FALSE(channel.negotiated_version().has_value());

    Buffer request;
    request.append(std::string_view("hello"));
    const auto response = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response->to_string(), "hello");

    ASSERT_TRUE(channel.negotiated_version().has_value());
    EXPECT_EQ(*channel.negotiated_version(), tinyrpc::RPC_PROTOCOL_VERSION_MAX);
    // The negotiation frame is not a request.
    EXPECT_EQ(server.request_count(), 1U);

    server.stop();
}

// A request whose deadline already passed is answered without reaching the
// handler: the caller stopped waiting before the frame arrived, so running it
// would only take a slot from a live call. A deadline still in the future is
// served normally, which is what makes the first case about the deadline rather
// than about the metadata block being rejected.
TEST(RpcServerMetadataTest, AnswersAnExpiredDeadlineWithoutDispatching) {
    EpollReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer server(reactor);
    std::atomic<int> handled{0};
    const auto echo = [&handled](std::string_view, BufferView request) -> Expected<Buffer> {
        handled.fetch_add(1);
        Buffer response;
        response.append(request);
        return response;
    };
    ASSERT_TRUE(server.register_service("Echo", echo).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(client.has_value());

    const Buffer expired = encode_request_with_deadline("Echo", 31, now_unix_ms() - 1000);
    ASSERT_EQ(::send(client->get(), expired.data(), expired.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(expired.size()));
    tinyrpc::codec::FrameHeader header;
    std::string payload;
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.type, tinyrpc::codec::MessageType::UNARY_RESPONSE);
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::DEADLINE_EXCEEDED);
    EXPECT_EQ(header.request_id, 31U);
    EXPECT_EQ(handled.load(), 0);

    const Buffer fresh = encode_request_with_deadline("Echo", 32, now_unix_ms() + 30000);
    ASSERT_EQ(::send(client->get(), fresh.data(), fresh.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(fresh.size()));
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::OK);
    EXPECT_EQ(header.request_id, 32U);
    EXPECT_EQ(payload, "hello");
    EXPECT_EQ(handled.load(), 1);

    client->reset();
    reactor.stop();
    loop.join();
    server.stop();
}

// The channel attaches its own call deadline once the peer speaks version 2, so a
// plain call over the negotiated connection still succeeds and the version is
// what the range says, not what the caller assumed.
TEST(RpcServerMetadataTest, ChannelSendsMetadataOnlyAtVersionTwo) {
    RpcServer server(1);
    const auto echo = [](std::string_view, BufferView request) -> Expected<Buffer> {
        Buffer response;
        response.append(request);
        return response;
    };
    ASSERT_TRUE(server.register_service("Echo", echo).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    RpcChannel channel("127.0.0.1", server.port(), 2000);
    tinyrpc::codec::TraceId trace_id{};
    trace_id[0] = 0x5A;
    channel.set_trace_context(trace_id, 0x99ULL);

    Buffer request;
    request.append(std::string_view("with trace"));
    const auto response = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response->to_string(), "with trace");
    EXPECT_EQ(*channel.negotiated_version(), tinyrpc::RPC_PROTOCOL_VERSION_METADATA);

    channel.clear_trace_context();
    const auto untraced = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(untraced.has_value()) << std::string(tinyrpc::to_string(untraced.error()));
    EXPECT_EQ(untraced->to_string(), "with trace");

    server.stop();
}

// A handler that is still running when the deadline passes is cut off: the timer
// answers DEADLINE_EXCEEDED through the same reply-once gate, so the caller stops
// waiting and the connection window slot comes back. The handler itself cannot be
// interrupted, and the reply it would have sent is dropped.
TEST(RpcServerDeadlineTest, ExpiresAnAsyncHandlerThatNeverReplies) {
    RpcServer::Options options;
    options.worker_count = 1;
    RpcServer server(1, options);
    const auto slow = [](RpcServer::RequestContext context, Buffer) {
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        context.reply(Buffer{});
    };
    ASSERT_TRUE(server.register_async_service("Slow", slow).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(client.has_value());
    const Buffer request = encode_request_with_deadline("Slow", 41, now_unix_ms() + 50);
    ASSERT_EQ(::send(client->get(), request.data(), request.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(request.size()));

    tinyrpc::codec::FrameHeader header;
    std::string payload;
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::DEADLINE_EXCEEDED);
    EXPECT_EQ(header.request_id, 41U);

    // The slot returns to the window even though the handler never answered.
    bool released = false;
    for (int spin = 0; spin < 300 && !released; ++spin) {
        released = server.inflight_requests() == 0;
        if (!released) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    EXPECT_TRUE(released);

    client->reset();
    server.stop();
}

// A handler that answers inside the deadline wins, and the timer that was armed
// for it must not produce a second response for the same request id.
TEST(RpcServerDeadlineTest, AnswersOnceWhenTheHandlerWins) {
    RpcServer::Options options;
    options.worker_count = 1;
    RpcServer server(1, options);
    ASSERT_TRUE(server
                    .register_async_service("Fast",
                                            [](RpcServer::RequestContext context, Buffer) {
                                                Buffer response;
                                                response.append(std::string_view("done"));
                                                context.reply(std::move(response));
                                            })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(client.has_value());
    const Buffer request = encode_request_with_deadline("Fast", 42, now_unix_ms() + 50);
    ASSERT_EQ(::send(client->get(), request.data(), request.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(request.size()));

    tinyrpc::codec::FrameHeader header;
    std::string payload;
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::OK);
    EXPECT_EQ(payload, "done");

    // Well past the deadline: a duplicated answer would already be on the wire.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    std::uint8_t extra[64];
    EXPECT_LE(::recv(client->get(), extra, sizeof(extra), MSG_DONTWAIT), 0);

    client->reset();
    server.stop();
}

// One trace across two hops: the client sets a trace id, the first server forwards
// it while serving, and the second server reports what it received. The relay is an
// async handler because that is the path that sees the incoming metadata.
TEST(RpcServerMetadataTest, ForwardsTraceContextToADownstreamHop) {
    RpcServer::Options options;
    options.worker_count = 1;

    RpcServer downstream(1, options);
    const auto report = [](RpcServer::RequestContext context, Buffer) {
        Buffer response;
        response.append(tinyrpc::codec::trace_log_fields(context.metadata()));
        context.reply(std::move(response));
    };
    ASSERT_TRUE(downstream.register_async_service("Report", report).has_value());
    ASSERT_TRUE(downstream.start("127.0.0.1", 0).has_value());
    downstream.start_background();

    RpcChannel forward("127.0.0.1", downstream.port(), 2000);
    RpcServer first(1, options);
    const auto relay = [&forward](RpcServer::RequestContext context, Buffer) {
        // Same trace, new span: the hop is visible without breaking the trace.
        forward.set_trace_context(tinyrpc::codec::child_metadata(context.metadata(), 0x31));
        Buffer request;
        context.reply(forward.call("Report", "Report", request.view()));
    };
    ASSERT_TRUE(first.register_async_service("Relay", relay).has_value());
    ASSERT_TRUE(first.start("127.0.0.1", 0).has_value());
    first.start_background();

    RpcChannel client("127.0.0.1", first.port(), 3000);
    tinyrpc::codec::TraceId trace_id{};
    trace_id.fill(0x11);
    client.set_trace_context(trace_id, 0x21);

    Buffer request;
    request.append(std::string_view("go"));
    const auto response = client.call("Relay", "Relay", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    const std::string reported = response->to_string();
    EXPECT_NE(reported.find("trace=11111111111111111111111111111111"), std::string::npos)
        << reported;
    // The second hop reports the span the first hop invented, not the client's.
    EXPECT_NE(reported.find("span=0000000000000031"), std::string::npos) << reported;

    first.stop();
    downstream.stop();
}

// A version 1 request: no metadata block, the shape a peer that negotiated 1 sends.
Buffer encode_plain_request(const char* service, std::uint64_t request_id, const char* body) {
    tinyrpc::codec::FrameHeader header;
    header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
    header.request_id = request_id;
    Buffer encoded;
    const auto result = tinyrpc::codec::encode_frame(header, BufferView(service),
                                                     BufferView("Echo"), BufferView(body), encoded);
    (void)result;
    return encoded;
}

// A request carrying trace ids and no deadline, which is the version 2 frame shape
// for a caller that only wants its calls correlated.
Buffer encode_traced_request(const char* service, std::uint64_t request_id,
                             const tinyrpc::codec::TraceId& trace_id, std::uint64_t span_id) {
    tinyrpc::codec::FrameMetadata metadata;
    metadata.trace_id = trace_id;
    metadata.span_id = span_id;
    tinyrpc::codec::FrameHeader header;
    header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
    header.request_id = request_id;
    Buffer encoded;
    const auto result = tinyrpc::codec::encode_frame(
        header, metadata, BufferView(service), BufferView("Echo"), BufferView("hello"), encoded);
    (void)result;
    return encoded;
}

// Keeps what the pipeline handed it: the server exports on its reactor thread while
// the test reads from its own, so the handover has to be synchronized.
class CollectingExporter final : public tinyrpc::trace::Exporter {
public:
    void export_span(const tinyrpc::trace::SpanRecord& span) override {
        std::lock_guard<std::mutex> lock(mutex_);
        spans_.push_back(span);
    }

    std::vector<tinyrpc::trace::SpanRecord> snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return spans_;
    }

    std::size_t count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return spans_.size();
    }

    // The export happens after the answer is queued, so a caller that reads the
    // response can still be ahead of the exporter.
    bool wait_for_count(std::size_t expected) const {
        for (int spin = 0; spin < 2000; ++spin) {
            if (count() == expected) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return count() == expected;
    }

private:
    mutable std::mutex mutex_;
    std::vector<tinyrpc::trace::SpanRecord> spans_;
};

Expected<Buffer> echo_service(std::string_view, BufferView request) {
    Buffer response;
    response.append(request);
    return response;
}

// A peer that negotiated version 1 has declared it will not send the metadata block.
// A frame carrying one is refused, and the same socket keeps serving the shape the
// peer did promise: the verdict is per connection and per frame, not a hang up.
TEST(RpcServerNegotiationStateTest, RefusesMetadataOnAVersionOneConnection) {
    EpollReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer server(reactor);
    ASSERT_TRUE(server.register_service("Echo", echo_service).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(client.has_value());

    const Buffer ping = encode_ping(51, {1, 1});
    ASSERT_EQ(::send(client->get(), ping.data(), ping.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(ping.size()));
    tinyrpc::codec::FrameHeader header;
    std::string payload;
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.type, tinyrpc::codec::MessageType::PING);
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::OK);

    tinyrpc::codec::TraceId trace_id{};
    trace_id.fill(0x22);
    const Buffer traced = encode_traced_request("Echo", 52, trace_id, 0x53);
    ASSERT_EQ(::send(client->get(), traced.data(), traced.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(traced.size()));
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.type, tinyrpc::codec::MessageType::UNARY_RESPONSE);
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::INVALID_REQUEST);
    EXPECT_EQ(header.request_id, 52U);

    // The frame the connection did negotiate is still served on the same socket.
    const Buffer plain = encode_plain_request("Echo", 53, "still here");
    ASSERT_EQ(::send(client->get(), plain.data(), plain.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(plain.size()));
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::OK);
    EXPECT_EQ(header.request_id, 53U);
    EXPECT_EQ(payload, "still here");

    client->reset();
    reactor.stop();
    loop.join();
    server.stop();
}

// The other half of the same rule: once the overlap reaches the metadata version, the
// block is exactly what the peer promised to send and it is served.
TEST(RpcServerNegotiationStateTest, AcceptsMetadataAfterNegotiatingTwo) {
    EpollReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer server(reactor);
    ASSERT_TRUE(server.register_service("Echo", echo_service).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(client.has_value());

    const Buffer ping = encode_ping(61, {1, tinyrpc::RPC_PROTOCOL_VERSION_METADATA});
    ASSERT_EQ(::send(client->get(), ping.data(), ping.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(ping.size()));
    tinyrpc::codec::FrameHeader header;
    std::string payload;
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::OK);

    tinyrpc::codec::TraceId trace_id{};
    trace_id.fill(0x33);
    const Buffer traced = encode_traced_request("Echo", 62, trace_id, 0x63);
    ASSERT_EQ(::send(client->get(), traced.data(), traced.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(traced.size()));
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::OK);
    EXPECT_EQ(header.request_id, 62U);
    EXPECT_EQ(payload, "hello");

    client->reset();
    reactor.stop();
    loop.join();
    server.stop();
}

// One served request produces one span, and it carries the ids the caller chose, so a
// collector can join the span to the client's log lines.
TEST(RpcServerTraceTest, ExportsASampledSpanForAServedRequest) {
    RpcServer::Options options;
    auto exporter = std::make_shared<CollectingExporter>();
    options.exporter = exporter;
    options.sampler = std::make_shared<tinyrpc::trace::AlwaysOnSampler>();
    RpcServer server(1, options);
    ASSERT_TRUE(server.register_service("Echo", echo_service).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    RpcChannel channel("127.0.0.1", server.port(), 2000);
    tinyrpc::codec::TraceId trace_id{};
    trace_id.fill(0x44);
    channel.set_trace_context(trace_id, 0x55);

    Buffer request;
    request.append(std::string_view("hello"));
    const auto response = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));

    ASSERT_TRUE(exporter->wait_for_count(1));
    const std::vector<tinyrpc::trace::SpanRecord> spans = exporter->snapshot();
    ASSERT_EQ(spans.size(), 1U);
    EXPECT_EQ(spans[0].trace_id, trace_id);
    EXPECT_EQ(spans[0].span_id, 0x55U);
    EXPECT_EQ(spans[0].service, "Echo");
    EXPECT_EQ(spans[0].method, "Echo");
    EXPECT_EQ(spans[0].status, tinyrpc::codec::RpcStatus::OK);
    EXPECT_GT(spans[0].start_unix_ns, 0U);

    // Still one after the answer: nothing exports a second time behind the caller.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(exporter->count(), 1U);

    server.stop();
}

// A sampler that says no keeps the request path exactly as cheap as an untraced
// server: the call still succeeds and nothing is exported.
TEST(RpcServerTraceTest, ExportsNothingWhenTheSamplerSaysNo) {
    RpcServer::Options options;
    auto exporter = std::make_shared<CollectingExporter>();
    options.exporter = exporter;
    options.sampler = std::make_shared<tinyrpc::trace::NeverSampleSampler>();
    RpcServer server(1, options);
    std::atomic<int> handled{0};
    ASSERT_TRUE(server
                    .register_service("Echo",
                                      [&handled](std::string_view, BufferView request) {
                                          handled.fetch_add(1);
                                          Buffer response;
                                          response.append(request);
                                          return response;
                                      })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    RpcChannel channel("127.0.0.1", server.port(), 2000);
    tinyrpc::codec::TraceId trace_id{};
    trace_id.fill(0x66);
    channel.set_trace_context(trace_id, 0x77);
    Buffer request;
    request.append(std::string_view("hello"));
    const auto response = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(handled.load(), 1);
    EXPECT_EQ(exporter->count(), 0U);

    server.stop();
}

// A request the deadline timer cut off produces one span, not one for the timer and
// one for the handler that answers late: the reply-once gate is what makes the
// exporter see a single outcome.
TEST(RpcServerTraceTest, ExportsOneSpanForADeadlineExpiredAsyncRequest) {
    RpcServer::Options options;
    options.worker_count = 1;
    auto exporter = std::make_shared<CollectingExporter>();
    options.exporter = exporter;
    options.sampler = std::make_shared<tinyrpc::trace::AlwaysOnSampler>();
    RpcServer server(1, options);
    ASSERT_TRUE(server
                    .register_async_service("Slow",
                                            [](RpcServer::RequestContext context, Buffer) {
                                                std::this_thread::sleep_for(
                                                    std::chrono::milliseconds(400));
                                                context.reply(Buffer{});
                                            })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(client.has_value());
    const Buffer request = encode_request_with_deadline("Slow", 71, now_unix_ms() + 50);
    ASSERT_EQ(::send(client->get(), request.data(), request.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(request.size()));

    tinyrpc::codec::FrameHeader header;
    std::string payload;
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::DEADLINE_EXCEEDED);

    ASSERT_TRUE(exporter->wait_for_count(1));
    std::vector<tinyrpc::trace::SpanRecord> spans = exporter->snapshot();
    ASSERT_EQ(spans.size(), 1U);
    EXPECT_EQ(spans[0].status, tinyrpc::codec::RpcStatus::DEADLINE_EXCEEDED);
    EXPECT_EQ(spans[0].service, "Slow");

    // The handler answers well after the cut off; that answer must not export a
    // second span for the same request.
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    EXPECT_EQ(exporter->count(), 1U);

    client->reset();
    server.stop();
}

// A caller that sends no ids still gets a traced request: the server mints them, so
// the span exists and the handler can forward the same trace downstream.
TEST(RpcServerTraceTest, MintsIdsForAPeerThatSentNone) {
    RpcServer::Options options;
    options.worker_count = 1;
    auto exporter = std::make_shared<CollectingExporter>();
    options.exporter = exporter;
    RpcServer server(1, options);
    std::atomic<bool> saw_ids{false};
    ASSERT_TRUE(server
                    .register_async_service("Report",
                                            [&saw_ids](RpcServer::RequestContext context, Buffer) {
                                                saw_ids.store(
                                                    context.metadata().trace_id.has_value() &&
                                                    context.metadata().span_id.has_value());
                                                context.reply(Buffer{});
                                            })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(client.has_value());
    const Buffer request = encode_request_with_deadline("Report", 81, now_unix_ms() + 30000);
    ASSERT_EQ(::send(client->get(), request.data(), request.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(request.size()));

    tinyrpc::codec::FrameHeader header;
    std::string payload;
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::OK);

    ASSERT_TRUE(exporter->wait_for_count(1));
    const std::vector<tinyrpc::trace::SpanRecord> spans = exporter->snapshot();
    ASSERT_EQ(spans.size(), 1U);
    // Minted, not zero: an all zero id is what "no trace" means on the wire.
    bool trace_id_is_zero = true;
    for (const std::uint8_t byte : spans[0].trace_id) {
        trace_id_is_zero = trace_id_is_zero && byte == 0;
    }
    EXPECT_FALSE(trace_id_is_zero);
    EXPECT_NE(spans[0].span_id, 0U);
    // The handler saw the same ids, which is what lets it continue the trace.
    EXPECT_TRUE(saw_ids.load());

    client->reset();
    server.stop();
}

// The client side of a traced hop: the channel records the call under the ids it
// sent, and the server records the same hop under the same ids. The kind is what
// tells the two records apart in a collector.
TEST(RpcChannelTraceTest, RecordsBothSidesOfOneHop) {
    RpcServer::Options options;
    auto server_spans = std::make_shared<CollectingExporter>();
    options.exporter = server_spans;
    options.sampler = std::make_shared<tinyrpc::trace::AlwaysOnSampler>();
    RpcServer server(1, options);
    ASSERT_TRUE(server.register_service("Echo", echo_service).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    auto client_spans = std::make_shared<CollectingExporter>();
    RpcChannel channel("127.0.0.1", server.port(), 2000);
    channel.set_trace_pipeline(std::make_shared<tinyrpc::trace::AlwaysOnSampler>(), client_spans);

    tinyrpc::codec::TraceId trace_id{};
    trace_id.fill(0x5C);
    channel.set_trace_context(trace_id, 0x5D);

    Buffer request;
    request.append(std::string_view("hello"));
    const auto response = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));

    // The channel exports before call() returns; the server exports on its reactor.
    const std::vector<tinyrpc::trace::SpanRecord> client = client_spans->snapshot();
    ASSERT_EQ(client.size(), 1U);
    EXPECT_EQ(client[0].kind, tinyrpc::trace::SpanKind::CLIENT);
    EXPECT_EQ(client[0].trace_id, trace_id);
    EXPECT_EQ(client[0].span_id, 0x5DU);
    EXPECT_EQ(client[0].status, tinyrpc::codec::RpcStatus::OK);

    ASSERT_TRUE(server_spans->wait_for_count(1));
    const std::vector<tinyrpc::trace::SpanRecord> server_side = server_spans->snapshot();
    ASSERT_EQ(server_side.size(), 1U);
    EXPECT_EQ(server_side[0].kind, tinyrpc::trace::SpanKind::SERVER);
    EXPECT_EQ(server_side[0].trace_id, client[0].trace_id);
    EXPECT_EQ(server_side[0].span_id, client[0].span_id);

    server.stop();
}

// A channel nobody set a context on still produces a traced call: it mints the ids,
// sends them, and the server picks them up. Without that, outbound tracing would
// require every call site to invent a trace id first.
TEST(RpcChannelTraceTest, StartsATraceWhenTheCallerSetNone) {
    RpcServer::Options options;
    auto server_spans = std::make_shared<CollectingExporter>();
    options.exporter = server_spans;
    RpcServer server(1, options);
    ASSERT_TRUE(server.register_service("Echo", echo_service).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    auto client_spans = std::make_shared<CollectingExporter>();
    RpcChannel channel("127.0.0.1", server.port(), 2000);
    channel.set_trace_pipeline(nullptr, client_spans);

    Buffer request;
    request.append(std::string_view("hello"));
    const auto response = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));

    const std::vector<tinyrpc::trace::SpanRecord> client = client_spans->snapshot();
    ASSERT_EQ(client.size(), 1U);
    EXPECT_NE(client[0].trace_id, tinyrpc::codec::TraceId{});
    EXPECT_NE(client[0].span_id, 0U);

    ASSERT_TRUE(server_spans->wait_for_count(1));
    const std::vector<tinyrpc::trace::SpanRecord> server_side = server_spans->snapshot();
    ASSERT_EQ(server_side.size(), 1U);
    // The server span is under the trace the channel minted, which is the whole point
    // of minting it on the client.
    EXPECT_EQ(server_side[0].trace_id, client[0].trace_id);

    server.stop();
}

// A channel whose sampler says no records nothing, and still sends whatever context
// the caller set: the sampler is about exporting, not about propagating.
TEST(RpcChannelTraceTest, ExportsNothingWhenTheSamplerSaysNo) {
    RpcServer server(1);
    ASSERT_TRUE(server.register_service("Echo", echo_service).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    auto client_spans = std::make_shared<CollectingExporter>();
    RpcChannel channel("127.0.0.1", server.port(), 2000);
    channel.set_trace_pipeline(std::make_shared<tinyrpc::trace::NeverSampleSampler>(),
                               client_spans);

    tinyrpc::codec::TraceId trace_id{};
    trace_id.fill(0x6C);
    channel.set_trace_context(trace_id, 0x6D);

    Buffer request;
    request.append(std::string_view("hello"));
    const auto response = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(client_spans->count(), 0U);

    server.stop();
}

// A failed call is a span too: the status is the reason to collect client spans in
// the first place, and the mapping has to agree with what the server would have said.
TEST(RpcChannelTraceTest, RecordsAFailedCallWithItsStatus) {
    RpcServer server(1);
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    auto client_spans = std::make_shared<CollectingExporter>();
    RpcChannel channel("127.0.0.1", server.port(), 2000);
    channel.set_trace_pipeline(std::make_shared<tinyrpc::trace::AlwaysOnSampler>(), client_spans);

    Buffer request;
    const auto response = channel.call("Missing", "Any", request.view());
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::SERVICE_NOT_FOUND);

    const std::vector<tinyrpc::trace::SpanRecord> client = client_spans->snapshot();
    ASSERT_EQ(client.size(), 1U);
    EXPECT_EQ(client[0].status, tinyrpc::codec::RpcStatus::SERVICE_NOT_FOUND);
    EXPECT_EQ(client[0].kind, tinyrpc::trace::SpanKind::CLIENT);

    server.stop();
}

}  // namespace
