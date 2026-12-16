// The HTTP/2 client, against the server in this tree: a real socket, a real preface exchange,
// and messages large enough to need flow control in both directions.
//
// The last three cases are the ones that matter to an operator: a bridge that reaches the same
// handler table as the native protocol, one that refuses a service it cannot serve
// synchronously, and one that carries the credential the interceptor chain was configured with.
#include "tinyrpc/http2/client.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "reactor_loop.hpp"

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/rpc/grpc_bridge.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::Expected;
using tinyrpc::http2::Client;
using tinyrpc::http2::ClientOptions;
using tinyrpc::http2::GrpcReply;
using tinyrpc::http2::GrpcRequest;
using tinyrpc::http2::GrpcStatus;
using tinyrpc::http2::Http2Server;
using tinyrpc::rpc::RpcServer;

class ClientTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        server_ = std::make_unique<Http2Server>(reactor_);
        server_->route("/echo/Echo", [](const GrpcRequest& request) {
            GrpcReply reply;
            reply.message = "echo:" + request.message;
            return reply;
        });
        server_->route("/echo/Fails", [](const GrpcRequest&) {
            GrpcReply reply;
            reply.status = GrpcStatus::PermissionDenied;
            reply.status_message = "not allowed";
            return reply;
        });
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_->stop();
    }

    std::uint16_t port() const { return server_->port(); }

    DefaultReactor reactor_;
    std::unique_ptr<Http2Server> server_;
    std::thread loop_;
};

TEST_F(ClientTest, AnswersAUnaryCall) {
    Client client;
    const Expected<void> connected = client.connect("127.0.0.1", port());
    ASSERT_TRUE(connected.has_value()) << tinyrpc::to_string(connected.error());
    ASSERT_TRUE(client.connected());
    EXPECT_TRUE(client.negotiated_protocol().empty()) << "h2c negotiates nothing";

    const auto result = client.unary("/echo/Echo", BufferView(std::string_view("ping")));
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(result.value().status, GrpcStatus::Ok);
    EXPECT_EQ(result.value().message, "echo:ping");
    EXPECT_EQ(server_->request_count(), 1U);
}

TEST_F(ClientTest, ReportsTheStatusOfARefusedCall) {
    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());
    const auto result = client.unary("/echo/Fails", BufferView(std::string_view("x")));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result.value().status, GrpcStatus::PermissionDenied);
    EXPECT_EQ(result.value().status_message, "not allowed");
    EXPECT_TRUE(result.value().message.empty());
}

TEST_F(ClientTest, ReportsAnUnknownMethodAsUnimplemented) {
    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());
    const auto result = client.unary("/echo/Missing", BufferView(std::string_view("x")));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result.value().status, GrpcStatus::Unimplemented);
}

// Larger than the 64 KiB a stream starts with, in both directions: the request has to wait for
// the server to grant window, and the reply has to be acknowledged as it is consumed.
TEST_F(ClientTest, CarriesAMessageLargerThanTheInitialWindow) {
    const std::string payload(300U * 1024U, 'q');
    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());
    const auto result = client.unary("/echo/Echo", BufferView(payload));
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(result.value().message, "echo:" + payload);
}

TEST_F(ClientTest, UsesOneConnectionForSequentialCalls) {
    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());
    for (int index = 0; index < 3; ++index) {
        const auto result = client.unary("/echo/Echo", BufferView(std::string_view("again")));
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(result.value().message, "echo:again");
    }
    EXPECT_EQ(server_->request_count(), 3U);
    EXPECT_EQ(server_->connection_count(), 1U) << "the connection is reused, not re-dialled";
}

TEST_F(ClientTest, RefusesAnOversizedMessageBeforeSendingIt) {
    ClientOptions options;
    options.max_message_size = 16;
    Client client(options);
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());
    const std::string payload(64, 'q');
    const auto result = client.unary("/echo/Echo", BufferView(payload));
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), tinyrpc::ErrorCode::LIMIT_EXCEEDED);
    EXPECT_EQ(server_->request_count(), 0U) << "nothing may reach the handler";
}

// ---------------------------------------------------------------------------
// The bridge: gRPC reaching a service table that the native protocol also answers from.
// ---------------------------------------------------------------------------

TEST(GrpcBridgeTest, ReachesTheHandlerTheNativeProtocolRegistered) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer rpc(reactor);
    ASSERT_TRUE(rpc.register_service("echo.Echo",
                                     [](std::string_view method, BufferView request) {
                                         tinyrpc::Buffer reply;
                                         std::string text = "native:";
                                         text += method;
                                         text += ':';
                                         text.append(request.as_string_view());
                                         reply.append(text);
                                         return tinyrpc::Expected<tinyrpc::Buffer>(
                                             std::move(reply));
                                     })
                    .has_value());
    Http2Server endpoint(reactor);
    tinyrpc::rpc::GrpcBridge bridge(rpc);
    bridge.attach(endpoint);
    ASSERT_TRUE(endpoint.start("127.0.0.1", 0).has_value());
    tinyrpc::test::ReactorLoop loop(reactor);

    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", endpoint.port()).has_value());
    const auto result = client.unary("/echo.Echo/Once", BufferView(std::string_view("hi")));
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(result.value().status, GrpcStatus::Ok);
    EXPECT_EQ(result.value().message, "native:Once:hi");
}

// A service whose handler answers from a worker thread cannot be waited for by a reactor
// caller, so the bridge declines instead of hanging the stream.
TEST(GrpcBridgeTest, DeclinesAServiceItCannotServeSynchronously) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer::Options options;
    options.worker_count = 1;
    RpcServer rpc(reactor, options);
    ASSERT_TRUE(rpc.register_async_service(
                       "slow.Service",
                       [](RpcServer::RequestContext context, tinyrpc::Buffer request) {
                           context.reply(tinyrpc::Expected<tinyrpc::Buffer>(std::move(request)));
                       })
                    .has_value());
    Http2Server endpoint(reactor);
    tinyrpc::rpc::GrpcBridge bridge(rpc);
    bridge.attach(endpoint);
    ASSERT_TRUE(endpoint.start("127.0.0.1", 0).has_value());
    tinyrpc::test::ReactorLoop loop(reactor);

    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", endpoint.port()).has_value());
    const auto result = client.unary("/slow.Service/Work", BufferView(std::string_view("x")));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result.value().status, GrpcStatus::Unimplemented);
}

TEST(GrpcBridgeTest, CarriesTheBearerTokenIntoTheInterceptorChain) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer::Options options;
    tinyrpc::rpc::AuthOptions auth;
    auth.credentials.push_back(tinyrpc::rpc::Credential{"s3cret", "grader"});
    options.interceptors.add(tinyrpc::rpc::make_auth_interceptor(auth));
    RpcServer rpc(reactor, options);
    ASSERT_TRUE(rpc.register_service("secure.Service",
                                     [](std::string_view, BufferView request) {
                                         tinyrpc::Buffer reply;
                                         reply.append(request);
                                         return tinyrpc::Expected<tinyrpc::Buffer>(
                                             std::move(reply));
                                     })
                    .has_value());
    Http2Server endpoint(reactor);
    tinyrpc::rpc::GrpcBridge bridge(rpc);
    bridge.attach(endpoint);
    ASSERT_TRUE(endpoint.start("127.0.0.1", 0).has_value());
    tinyrpc::test::ReactorLoop loop(reactor);

    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", endpoint.port()).has_value());
    const auto denied = client.unary("/secure.Service/Call", BufferView(std::string_view("x")));
    ASSERT_TRUE(denied.has_value());
    EXPECT_EQ(denied.value().status, GrpcStatus::Unauthenticated);

    // The same call with the token the chain knows: the bridge reads `authorization: Bearer`
    // and hands it to the interceptor as the metadata field it was written for.
    tinyrpc::http2::GrpcRequest request;
    request.path = "/secure.Service/Call";
    request.message = "x";
    request.metadata.push_back(tinyrpc::http2::HeaderField{"authorization", "Bearer s3cret"});
    const tinyrpc::http2::GrpcReply reply = bridge.call(request);
    EXPECT_EQ(reply.status, GrpcStatus::Ok);
    EXPECT_EQ(reply.message, "x");
}

}  // namespace