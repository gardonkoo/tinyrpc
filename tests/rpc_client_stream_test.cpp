// The facade half of streaming: a stream has to walk the same chain a call does, and it
// has to report its outcome when it closes rather than when it opens. These cases use the
// raw server and channel API, not generated stubs, so a failure here points at the facade
// and not at idlc.
#include "tinyrpc/rpc/rpc_client.hpp"

#include <atomic>
#include <chrono>  // IWYU pragma: keep
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "collecting_exporter.hpp"
#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/trace/sampler.hpp"
#include "tinyrpc/trace/span.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::rpc::RpcClient;
using tinyrpc::rpc::RpcClientOptions;
using tinyrpc::rpc::RpcServer;

// Echoes each message back with a suffix, and ends when the caller half closes. The
// simplest handler that keeps a stream open long enough to watch the facade hold it.
void echo_stream(RpcServer::ServerStream stream) {
    Buffer message;
    while (true) {
        const Expected<bool> received = stream.recv(message);
        if (!received) {
            return;
        }
        if (!received.value()) {
            return;
        }
        Buffer answer;
        answer.append(message.view());
        answer.append(std::string_view("!"));
        if (!stream.send(answer.view())) {
            return;
        }
    }
}

class RpcClientStreamTest : public ::testing::Test {
protected:
    void SetUp() override {
        RpcServer::Options options;
        options.worker_count = 2;
        server_ = std::make_unique<RpcServer>(1, options);
        ASSERT_TRUE(server_->register_stream_service("Stream", echo_stream).has_value());
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        server_->start_background();
    }

    void TearDown() override {
        if (server_ != nullptr) {
            server_->stop();
        }
    }

    std::unique_ptr<RpcServer> server_;
};

Buffer text(std::string_view value) {
    Buffer buffer;
    buffer.append(value);
    return buffer;
}

// The handle is the caller's to keep, and the client that opened it need not outlive it. The core
// therefore outlives the facade: closing the handle afterwards still settles its attempt against a
// live breaker and still reports the outcome, rather than reaching into a freed client.
TEST_F(RpcClientStreamTest, AStreamHandleOutlivesTheClientThatOpenedIt) {
    std::optional<RpcClient::ClientStream> held;
    {
        RpcClient client;
        ASSERT_TRUE(client.add_node("node", "127.0.0.1", server_->port()).has_value());
        Expected<RpcClient::ClientStream> opened = client.open_stream("Stream", "Echo");
        ASSERT_TRUE(opened.has_value()) << tinyrpc::to_string(opened.error());
        held.emplace(std::move(opened.value()));
        EXPECT_TRUE(held->valid());
    }

    ASSERT_TRUE(held.has_value());
    held->close();
    EXPECT_FALSE(held->valid());
    const Expected<void> late = held->send(text("late").view());
    EXPECT_FALSE(late.has_value());
}

// A stream is a connection held for its lifetime, so a caller that lets the handle go
// must not leave the pool believing it is still out: this is the lease returning, checked
// through the same counter an operator would read.
TEST_F(RpcClientStreamTest, HoldsItsConnectionUntilItCloses) {
    RpcClient client;
    ASSERT_TRUE(client.add_node("node", "127.0.0.1", server_->port()).has_value());

    {
        Expected<RpcClient::ClientStream> opened = client.open_stream("Stream", "Echo");
        ASSERT_TRUE(opened.has_value());
        RpcClient::ClientStream stream = std::move(opened.value());
        EXPECT_EQ(client.live_connection_count(), 1U);
        EXPECT_TRUE(stream.valid());

        EXPECT_TRUE(stream.send(text("hi").view()).has_value());
        Buffer answer;
        ASSERT_TRUE(stream.recv(answer).has_value());
        EXPECT_EQ(std::string(answer.view().as_string_view()), "hi!");
    }
    // The handle went out of scope: the connection went back to the pool rather than being
    // dropped, so the next stream reuses it instead of dialling again.
    {
        Expected<RpcClient::ClientStream> again = client.open_stream("Stream", "Echo");
        ASSERT_TRUE(again.has_value());
        EXPECT_EQ(client.live_connection_count(), 1U);
    }
}

// close() is the moment the lease returns. A caller that reports its outcome and then keeps the
// handle -- to log the node, say -- must not leave the pool believing a connection is still out:
// with one connection allowed per node, a second open can only succeed if the first gave it back.
TEST_F(RpcClientStreamTest, CloseReturnsTheConnectionToThePool) {
    RpcClientOptions options;
    options.pool.max_connections = 1;
    RpcClient client(options);
    ASSERT_TRUE(client.add_node("node", "127.0.0.1", server_->port()).has_value());

    Expected<RpcClient::ClientStream> opened = client.open_stream("Stream", "Echo");
    ASSERT_TRUE(opened.has_value());
    RpcClient::ClientStream first = std::move(opened.value());
    first.close();
    EXPECT_FALSE(first.valid());

    const Expected<RpcClient::ClientStream> second = client.open_stream("Stream", "Echo");
    ASSERT_TRUE(second.has_value()) << tinyrpc::to_string(second.error());
}

// Reporting is once-only whatever the caller does: closing twice, and the destructor closing what
// was already closed, is still one outcome and one span.
TEST_F(RpcClientStreamTest, CloseIsIdempotent) {
    auto exporter = std::make_shared<tinyrpc::testing::CollectingExporter>();
    RpcClient client;
    client.set_trace_pipeline(std::make_shared<tinyrpc::trace::AlwaysOnSampler>(), exporter);
    ASSERT_TRUE(client.add_node("node", "127.0.0.1", server_->port()).has_value());

    Expected<RpcClient::ClientStream> opened = client.open_stream("Stream", "Echo");
    ASSERT_TRUE(opened.has_value());
    RpcClient::ClientStream stream = std::move(opened.value());
    stream.close();
    stream.close();
    ASSERT_TRUE(exporter->wait_for_count(1));
    EXPECT_EQ(exporter->count(), 1U);
}

// A spent handle says so rather than writing on a conversation somebody else may be having now
// that its connection went back to the pool.
TEST_F(RpcClientStreamTest, ASpentHandleRefusesTheStream) {
    RpcClient client;
    ASSERT_TRUE(client.add_node("node", "127.0.0.1", server_->port()).has_value());

    Expected<RpcClient::ClientStream> opened = client.open_stream("Stream", "Echo");
    ASSERT_TRUE(opened.has_value());
    RpcClient::ClientStream stream = std::move(opened.value());
    stream.close();

    EXPECT_FALSE(stream.valid());
    EXPECT_EQ(stream.send(text("x").view()).error(), ErrorCode::CONNECTION_CLOSED);
    Buffer out;
    EXPECT_EQ(stream.recv(out).error(), ErrorCode::CONNECTION_CLOSED);
    EXPECT_EQ(stream.finish().error(), ErrorCode::CONNECTION_CLOSED);
}

// A dry bucket refuses the open before anything is dialled, exactly as it does for a call.
TEST_F(RpcClientStreamTest, RefusesToOpenWhenTheBucketIsDry) {
    RpcClientOptions options;
    options.rate_per_second = 1.0;
    options.burst_capacity = 1.0;
    RpcClient client(options);
    ASSERT_TRUE(client.add_node("node", "127.0.0.1", server_->port()).has_value());

    {
        Expected<RpcClient::ClientStream> first = client.open_stream("Stream", "Echo");
        ASSERT_TRUE(first.has_value());
    }
    const Expected<RpcClient::ClientStream> second = client.open_stream("Stream", "Echo");
    ASSERT_FALSE(second.has_value());
    EXPECT_EQ(second.error(), ErrorCode::OVERLOADED);
}

// A stream is inside an attempt for as long as it is open, and the count has to come back when it
// ends -- including the end where the caller just walks away. A leaked count would bias a
// load-placing strategy against a node nobody blamed.
TEST_F(RpcClientStreamTest, AttemptIsClosedWhenTheCallerAbandons) {
    RpcClient client;
    ASSERT_TRUE(
        client.set_balancer(std::make_unique<tinyrpc::governance::P2CLoadBalancer>(7)).has_value());
    ASSERT_TRUE(client.add_node("node", "127.0.0.1", server_->port()).has_value());

    {
        Expected<RpcClient::ClientStream> opened = client.open_stream("Stream", "Echo");
        ASSERT_TRUE(opened.has_value());
        RpcClient::ClientStream stream = std::move(opened.value());
        EXPECT_EQ(client.balancer().node_at(0)->inflight(), 1U);
        EXPECT_TRUE(stream.send(text("hi").view()).has_value());
    }
    // Walked away with the conversation unfinished: the count returns without a verdict.
    EXPECT_EQ(client.balancer().node_at(0)->inflight(), 0U);
    EXPECT_EQ(client.balancer().node_at(0)->consecutive_failures(), 0U);
}

// One span per stream, exported when it closes: the duration of a stream is the duration
// of the conversation, which is why exporting at the open would be a lie.
TEST_F(RpcClientStreamTest, ExportsOneSpanWhenTheStreamCloses) {
    auto exporter = std::make_shared<tinyrpc::testing::CollectingExporter>();
    RpcClient client;
    client.set_trace_pipeline(std::make_shared<tinyrpc::trace::AlwaysOnSampler>(), exporter);
    ASSERT_TRUE(client.add_node("node", "127.0.0.1", server_->port()).has_value());

    {
        Expected<RpcClient::ClientStream> opened = client.open_stream("Stream", "Echo");
        ASSERT_TRUE(opened.has_value());
        RpcClient::ClientStream stream = std::move(opened.value());
        EXPECT_TRUE(stream.send(text("x").view()).has_value());
        Buffer answer;
        ASSERT_TRUE(stream.recv(answer).has_value());
        EXPECT_EQ(exporter->count(), 0U);
    }
    ASSERT_TRUE(exporter->wait_for_count(1));
    const std::vector<tinyrpc::trace::SpanRecord> spans = exporter->snapshot();
    ASSERT_EQ(spans.size(), 1U);
    EXPECT_EQ(spans[0].kind, tinyrpc::trace::SpanKind::CLIENT);
    EXPECT_EQ(spans[0].service, "Stream");
    EXPECT_EQ(spans[0].method, "Echo");
    EXPECT_EQ(spans[0].status, tinyrpc::codec::RpcStatus::OK);
    EXPECT_EQ(spans[0].peer, "node");
}

// A caller that cancels is not a node failure, and a caller that never opened anything is
// not a stream: the feedback loop must not isolate a healthy backend for either.
TEST_F(RpcClientStreamTest, ACancelledStreamDoesNotIsolateTheNode) {
    RpcClientOptions options;
    options.health.failure_threshold = 1;
    RpcClient client(options);
    ASSERT_TRUE(client.add_node("node", "127.0.0.1", server_->port()).has_value());

    {
        Expected<RpcClient::ClientStream> opened = client.open_stream("Stream", "Echo");
        ASSERT_TRUE(opened.has_value());
        RpcClient::ClientStream stream = std::move(opened.value());
        stream.cancel();
    }
    // Still selectable: one failure would have isolated a node with threshold 1.
    Expected<RpcClient::ClientStream> again = client.open_stream("Stream", "Echo");
    ASSERT_TRUE(again.has_value());
}

// A handler parked on a stream nobody speaks on must not hold the shutdown: the sweep
// fails every open stream before the worker pool is joined, so stop() returns in the time
// it takes to wake the handler rather than in the time it takes the peer to time out.
TEST_F(RpcClientStreamTest, StopDoesNotWaitForAStreamWhoseHandlerIsParked) {
    RpcClient client;
    ASSERT_TRUE(client.add_node("node", "127.0.0.1", server_->port()).has_value());

    Expected<RpcClient::ClientStream> opened = client.open_stream("Stream", "Echo");
    ASSERT_TRUE(opened.has_value());

    const auto started = std::chrono::steady_clock::now();
    server_->stop();
    server_.reset();
    const auto waited = std::chrono::steady_clock::now() - started;
    EXPECT_LT(waited, std::chrono::seconds(5));

    // The handle still closes cleanly after the server went away.
    opened.value().cancel();
}

// The sweep and the admission of a START are ordered by one mutex, so a stream that
// arrives while stop() runs is either swept or refused. Without that, a handler could be
// dispatched for a stream the sweep had already passed, park in recv(), and hold the join
// until the stream's own deadline.
TEST_F(RpcClientStreamTest, StopIsBoundedWhileStreamsAreStillOpening) {
    RpcClient client;
    ASSERT_TRUE(client.add_node("node", "127.0.0.1", server_->port()).has_value());

    std::atomic<bool> stop_opening{false};
    std::thread opener([&client, &stop_opening] {
        for (int index = 0; index < 200 && !stop_opening.load(std::memory_order_acquire); ++index) {
            Expected<RpcClient::ClientStream> opened = client.open_stream("Stream", "Echo");
            if (!opened.has_value()) {
                return;
            }
        }
    });

    const auto started = std::chrono::steady_clock::now();
    server_->stop();
    const auto waited = std::chrono::steady_clock::now() - started;
    stop_opening.store(true, std::memory_order_release);
    opener.join();
    server_.reset();
    EXPECT_LT(waited, std::chrono::seconds(10));
}

// The refusal at the open is a real outcome and feeds the health state: a node that
// answers nothing is isolated, and the second open says so instead of dialling again.
TEST_F(RpcClientStreamTest, AnOpenThatFailsIsolatesTheNode) {
    RpcClientOptions options;
    options.health.failure_threshold = 1;
    RpcClient client(options);
    ASSERT_TRUE(client.add_node("gone", "127.0.0.1", server_->port()).has_value());
    server_->stop();
    server_.reset();

    const Expected<RpcClient::ClientStream> opened = client.open_stream("Stream", "Echo");
    ASSERT_FALSE(opened.has_value());

    const Expected<RpcClient::ClientStream> second = client.open_stream("Stream", "Echo");
    ASSERT_FALSE(second.has_value());
    EXPECT_EQ(second.error(), ErrorCode::NO_AVAILABLE_BACKEND);
}

// A producer that outruns its reader has to wait rather than queue. The handler pushes five
// times what one window holds, the client pauses before draining, and everything still
// arrives in one piece: with the window the server blocks in send(), and without it this
// would only work because the client queue has no bound.
void burst_stream(RpcServer::ServerStream stream) {
    const std::string unit(4096, 'y');
    for (std::size_t index = 0; index < 200; ++index) {
        Buffer message;
        message.append(unit);
        if (!stream.send(message.view())) {
            return;
        }
    }
}

// A single message larger than the whole window goes through when nothing is in flight,
// because splitting it would be the only alternative and a message is never split.
void oversized_stream(RpcServer::ServerStream stream) {
    Buffer message;
    message.append(std::string(tinyrpc::RPC_STREAM_WINDOW_BYTES + 4096, 'z'));
    (void)stream.send(message.view());
}

TEST_F(RpcClientStreamTest, WaitsForCreditInsteadOfOutrunningTheReader) {
    RpcServer::Options options;
    options.worker_count = 1;
    RpcServer server(1, options);
    ASSERT_TRUE(server.register_stream_service("Burst", burst_stream).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    RpcClient client;
    ASSERT_TRUE(client.add_node("node", "127.0.0.1", server.port()).has_value());
    Expected<RpcClient::ClientStream> opened = client.open_stream("Burst", "Go");
    ASSERT_TRUE(opened.has_value());
    RpcClient::ClientStream stream = std::move(opened.value());

    Buffer message;
    ASSERT_TRUE(stream.recv(message).has_value());
    EXPECT_EQ(message.view().size(), 4096U);
    // Not reading for a moment lets the server fill its window and block in send().
    std::this_thread::sleep_for(std::chrono::milliseconds(60));

    std::size_t count = 1;
    std::size_t bytes = message.view().size();
    while (true) {
        const Expected<bool> received = stream.recv(message);
        ASSERT_TRUE(received.has_value()) << tinyrpc::to_string(received.error());
        if (!received.value()) {
            break;
        }
        ++count;
        bytes += message.view().size();
    }
    // 800 KiB through a 256 KiB window: every message arrived, and the ones that had to
    // wait were the credit, not a queue.
    EXPECT_EQ(count, 200U);
    EXPECT_EQ(bytes, 200U * 4096U);
    stream.cancel();
    server.stop();
}

TEST_F(RpcClientStreamTest, SendsOneMessageLargerThanTheWindow) {
    RpcServer::Options options;
    options.worker_count = 1;
    RpcServer server(1, options);
    ASSERT_TRUE(server.register_stream_service("Big", oversized_stream).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    RpcClient client;
    ASSERT_TRUE(client.add_node("node", "127.0.0.1", server.port()).has_value());
    Expected<RpcClient::ClientStream> opened = client.open_stream("Big", "Go");
    ASSERT_TRUE(opened.has_value());
    RpcClient::ClientStream stream = std::move(opened.value());

    Buffer message;
    ASSERT_TRUE(stream.recv(message).has_value());
    EXPECT_EQ(message.view().size(), tinyrpc::RPC_STREAM_WINDOW_BYTES + 4096);
    Buffer next;
    const Expected<bool> end = stream.recv(next);
    ASSERT_TRUE(end.has_value()) << tinyrpc::to_string(end.error());
    EXPECT_FALSE(end.value());
    stream.cancel();
    server.stop();
}

}  // namespace
