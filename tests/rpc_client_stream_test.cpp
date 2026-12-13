// The facade half of streaming: a stream has to walk the same chain a call does, and it
// has to report its outcome when it closes rather than when it opens. These cases use the
// raw server and channel API, not generated stubs, so a failure here points at the facade
// and not at idlc.
#include "tinyrpc/rpc/rpc_client.hpp"

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "collecting_exporter.hpp"
#include "tinyrpc/codec/frame.hpp"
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

}  // namespace
