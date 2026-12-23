// The other family carries traffic.
//
// Everything else in the suite speaks IPv4, so a socket layer that merely accepted "::1"
// would pass it: the parsers are tested, `socket_family()` is tested, and nothing has ever
// been served over the family the transport now claims to speak. These cases stand each
// server up on the IPv6 loopback and ask it to do what it does over IPv4 -- one unary call,
// one stream, one HTTP/1 request, one gRPC call -- and read back the peer text the accept
// path recorded, because that text is what a limiter buckets and what an audit line prints.
//
// They skip where the host has no IPv6 loopback (some container and CI images), which is the
// call the socket cases already make.
#include "test_socket_compat.hpp"

#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include "gtest/gtest.h"
#include "reactor_loop.hpp"

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/governance/peer_limiter.hpp"
#include "tinyrpc/http/http_client.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"
#include "tinyrpc/http2/client.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/rpc/rpc_client.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::http::HttpClient;
using tinyrpc::http::HttpClientOptions;
using tinyrpc::http::HttpMethod;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::HttpServer;
using tinyrpc::http2::Client;
using tinyrpc::http2::GrpcReply;
using tinyrpc::http2::GrpcRequest;
using tinyrpc::http2::GrpcStatus;
using tinyrpc::http2::Http2Server;
using tinyrpc::rpc::CallContext;
using tinyrpc::rpc::Interceptor;
using tinyrpc::rpc::Next;
using tinyrpc::rpc::RpcChannel;
using tinyrpc::rpc::RpcClient;
using tinyrpc::rpc::RpcServer;

Buffer text(std::string_view value) {
    Buffer buffer;
    buffer.append(value);
    return buffer;
}

// The peer text one case read, written by whichever thread served the call or the request.
class PeerSink {
public:
    void set(std::string_view peer) {
        const std::lock_guard<std::mutex> guard(mutex_);
        peer_ = std::string(peer);
    }

    [[nodiscard]] std::string get() const {
        const std::lock_guard<std::mutex> guard(mutex_);
        return peer_;
    }

private:
    mutable std::mutex mutex_;
    std::string peer_;
};

// Echoes the payload back under the one method name the cases call.
Expected<Buffer> echo_service(std::string_view method, BufferView request) {
    if (method != "Echo") {
        return ErrorCode::METHOD_NOT_FOUND;
    }
    Buffer response;
    response.append(request);
    return response;
}

// The same handler a stream needs: answers each message with a suffix and ends when the
// caller half closes.
void echo_stream(RpcServer::ServerStream stream) {
    Buffer message;
    while (true) {
        const Expected<bool> received = stream.recv(message);
        if (!received || !received.value()) {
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

// The peer the accept path recorded, as a link sees it. A call that arrived over a socket
// always has one, so an empty read is the failure this link reports rather than a value.
std::shared_ptr<PeerSink> record_peer(RpcServer::Options& options) {
    auto sink = std::make_shared<PeerSink>();
    options.interceptors.add(Interceptor([sink](CallContext& context, const Next& next) {
        sink->set(context.peer);
        return next();
    }));
    return sink;
}

}  // namespace

// A unary call over the v6 loopback: the listener bound one family, the channel dialled the
// same literal, and the reply the peer sent came back -- with the peer text the server saw.
TEST(Ipv6RoundTripTest, AnswersAUnaryCallOverTheV6Loopback) {
    if (!tinyrpc::test::has_ipv6_loopback()) {
        GTEST_SKIP() << "no IPv6 loopback on this host";
    }
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());

    RpcServer::Options options;
    const std::shared_ptr<PeerSink> sink = record_peer(options);
    RpcServer server(reactor, options);
    ASSERT_TRUE(server.register_service("Echo", echo_service).has_value());
    ASSERT_TRUE(server.start("::1", 0).has_value());
    tinyrpc::test::ReactorLoop loop(reactor);

    RpcChannel channel("::1", server.port(), 5000);
    const Buffer request = text("over-v6");
    const auto reply = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(reply.has_value()) << tinyrpc::to_string(reply.error());
    EXPECT_EQ(reply.value().view().as_string_view(), "over-v6");
    EXPECT_EQ(sink->get(), "::1") << "the accept path recorded a peer the call can be bucketed by";
}

// A stream over the v6 loopback: the facade opens one, the server's streaming service answers
// message by message, and the handle's connection travels the same dial the call used.
TEST(Ipv6RoundTripTest, StreamsOverTheV6Loopback) {
    if (!tinyrpc::test::has_ipv6_loopback()) {
        GTEST_SKIP() << "no IPv6 loopback on this host";
    }
    RpcServer::Options options;
    options.worker_count = 2;
    RpcServer server(1, options);
    ASSERT_TRUE(server.register_stream_service("Stream", echo_stream).has_value());
    ASSERT_TRUE(server.start("::1", 0).has_value());
    server.start_background();

    RpcClient client;
    ASSERT_TRUE(client.add_node("node", "::1", server.port()).has_value());
    auto opened = client.open_stream("Stream", "Echo");
    ASSERT_TRUE(opened.has_value()) << tinyrpc::to_string(opened.error());
    RpcClient::ClientStream stream = std::move(opened.value());
    ASSERT_TRUE(stream.valid());

    const Buffer request = text("hi");
    ASSERT_TRUE(stream.send(request.view()).has_value());
    Buffer answer;
    const auto received = stream.recv(answer);
    ASSERT_TRUE(received.has_value()) << tinyrpc::to_string(received.error());
    ASSERT_TRUE(received.value()) << "the stream ended before it answered";
    EXPECT_EQ(answer.view().as_string_view(), "hi!");

    stream.close();
    server.stop();
}

// An HTTP/1 exchange over the v6 loopback, with the request's peer read in the handler: the
// same field the edge policy buckets and the audit record prints.
TEST(Ipv6RoundTripTest, AnswersAnHttpRequestOverTheV6Loopback) {
    if (!tinyrpc::test::has_ipv6_loopback()) {
        GTEST_SKIP() << "no IPv6 loopback on this host";
    }
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());

    auto sink = std::make_shared<PeerSink>();
    HttpServer server(reactor);
    ASSERT_TRUE(server
                    .route(HttpMethod::GET, "/probe",
                           [sink](const HttpRequest& request) {
                               sink->set(request.peer);
                               HttpResponse response;
                               response.body = "v6-body";
                               return response;
                           })
                    .has_value());
    ASSERT_TRUE(server.start("::1", 0).has_value());
    tinyrpc::test::ReactorLoop loop(reactor);

    HttpClient client("::1", server.port(), HttpClientOptions{5000, 5000, 5000});
    const auto response = client.get("/probe");
    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response.value().status, 200);
    EXPECT_EQ(response.value().body, "v6-body");
    EXPECT_EQ(sink->get(), "::1") << "the handler saw the peer the kernel reported";
}

// A gRPC unary call over the v6 loopback: HTTP/2 preface, SETTINGS and HPACK over a socket
// bound to one family, which is the path an h2 endpoint takes when it is not behind a mux.
TEST(Ipv6RoundTripTest, AnswersAGrpcCallOverTheV6Loopback) {
    if (!tinyrpc::test::has_ipv6_loopback()) {
        GTEST_SKIP() << "no IPv6 loopback on this host";
    }
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());

    Http2Server server(reactor);
    server.route("/echo/Echo", [](const GrpcRequest& request) {
        GrpcReply reply;
        reply.message = "echo:" + request.message;
        return reply;
    });
    ASSERT_TRUE(server.start("::1", 0).has_value());
    tinyrpc::test::ReactorLoop loop(reactor);

    Client client;
    const Expected<void> connected = client.connect("::1", server.port());
    ASSERT_TRUE(connected.has_value()) << tinyrpc::to_string(connected.error());
    const auto result = client.unary("/echo/Echo", BufferView(std::string_view("ping")));
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(result.value().status, GrpcStatus::Ok);
    EXPECT_EQ(result.value().message, "echo:ping");
}

// What the recorded peer text is worth to the layer that counts it: the address the accept
// path reported and any other address in its block are one bucket, which is what keeps a
// limiter's counters -- and the audit lines that carry the same text -- from naming the same
// neighbour twice. The counters themselves carry no peer label, so there is nothing v6
// specific to read there; the text is what flows into them.
TEST(Ipv6RoundTripTest, HandsTheV6PeerTextToTheShed) {
    if (!tinyrpc::test::has_ipv6_loopback()) {
        GTEST_SKIP() << "no IPv6 loopback on this host";
    }
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());

    RpcServer::Options options;
    const std::shared_ptr<PeerSink> sink = record_peer(options);
    RpcServer server(reactor, options);
    ASSERT_TRUE(server.register_service("Echo", echo_service).has_value());
    ASSERT_TRUE(server.start("::1", 0).has_value());
    tinyrpc::test::ReactorLoop loop(reactor);

    RpcChannel channel("::1", server.port(), 5000);
    const Buffer request = text("bucket-me");
    ASSERT_TRUE(channel.call("Echo", "Echo", request.view()).has_value());

    const std::string peer = sink->get();
    ASSERT_EQ(peer, "::1");
    EXPECT_EQ(tinyrpc::governance::peer_key(peer), "::/64");
    EXPECT_EQ(tinyrpc::governance::peer_key(peer), tinyrpc::governance::peer_key("0:0:0:0:0:0:0:1"))
        << "two spellings of one address are one neighbour";

    tinyrpc::governance::PeerRateLimiter limiter;
    ASSERT_TRUE(limiter.allow_peer(peer, 0));
    ASSERT_TRUE(limiter.allow_peer("::2", 0));
    EXPECT_EQ(limiter.tracked_peers(), 1U) << "the block is charged once, not once per address";
}
