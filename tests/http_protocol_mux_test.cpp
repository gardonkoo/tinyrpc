// One listener, two versions. The plaintext cases prove the preface decides, and the TLS cases
// prove ALPN decides before a byte of application data exists -- which is the only way a port
// behind TLS can answer both without guessing.
#include "tinyrpc/http/protocol_mux.hpp"

#include "test_socket_compat.hpp"

#include <cerrno>  // IWYU pragma: keep
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <gtest/gtest.h>

#include "tls_fixture.hpp"

#include "reactor_loop.hpp"

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/http/http_client.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"
#include "tinyrpc/http2/client.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/tls/registry.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/net/tls/tls_transport.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace {

using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::Expected;
using tinyrpc::http::HttpClient;
using tinyrpc::http::HttpClientOptions;
using tinyrpc::http::HttpMethod;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::HttpServer;
using tinyrpc::http::ProtocolMux;
using tinyrpc::http2::Client;
using tinyrpc::http2::GrpcReply;
using tinyrpc::http2::GrpcRequest;
using tinyrpc::http2::Http2Server;

// Bytes written by hand and the bytes that come back: what a plain HTTP/1 client sends first,
// which is what the mux has to tell apart from `PRI ` -- and what it does with a line that is
// not a request at all.
std::string raw_exchange(std::uint16_t port, std::string_view request) {
    const auto socket = tinyrpc::connect_tcp("127.0.0.1", port, 1000);
    if (!socket.has_value()) {
        return {};
    }
    std::size_t offset = 0;
    while (offset < request.size()) {
        const ssize_t sent =
            tinyrpc::test::send_bytes(socket->get(), request.data() + offset,
                                      request.size() - offset, tinyrpc::SEND_NO_SIGNAL_FLAGS);
        if (sent <= 0) {
            return {};
        }
        offset += static_cast<std::size_t>(sent);
    }
    std::string response;
    for (;;) {
        char chunk[4096];
        const ssize_t received = tinyrpc::test::recv_bytes(socket->get(), chunk, sizeof(chunk), 0);
        if (received > 0) {
            response.append(chunk, static_cast<std::size_t>(received));
            continue;
        }
        if (received == 0) {
            return response;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            pollfd pending{};
            pending.fd = socket->get();
            pending.events = POLLIN;
            if (tinyrpc::test::poll(&pending, 1, 2000) <= 0) {
                return response;
            }
            continue;
        }
        return response;
    }
}

class ProtocolMuxTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        http1_ = std::make_unique<HttpServer>(reactor_);
        (void)http1_->route(HttpMethod::GET, "/health", [](const HttpRequest&) {
            HttpResponse response;
            response.body = "http1-ok";
            return response;
        });
        http2_ = std::make_unique<Http2Server>(reactor_);
        http2_->route("/echo/Echo", [](const GrpcRequest& request) {
            GrpcReply reply;
            reply.message = "http2:" + request.message;
            return reply;
        });
        mux_ = std::make_unique<ProtocolMux>(reactor_);
        mux_->use_http1(*http1_);
        mux_->use_http2(*http2_);
        ASSERT_TRUE(mux_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        mux_->stop();
        http1_->stop();
        http2_->stop();
    }

    DefaultReactor reactor_;
    std::unique_ptr<HttpServer> http1_;
    std::unique_ptr<Http2Server> http2_;
    std::unique_ptr<ProtocolMux> mux_;
    std::thread loop_;
};

TEST_F(ProtocolMuxTest, AnswersBothVersionsOnOnePlaintextPort) {
    const std::string response = raw_exchange(mux_->port(),
                                              "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                                              "Connection: close\r\n\r\n");
    ASSERT_FALSE(response.empty()) << "the first bytes must be enough to choose HTTP/1";
    EXPECT_NE(response.find("200"), std::string::npos);
    EXPECT_NE(response.find("http1-ok"), std::string::npos);

    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", mux_->port()).has_value());
    const auto result = client.unary("/echo/Echo", BufferView(std::string_view("hi")));
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(result.value().message, "http2:hi");

    EXPECT_EQ(mux_->http1_connection_count(), 1U);
    EXPECT_EQ(mux_->http2_connection_count(), 1U);
    EXPECT_EQ(mux_->refused_connection_count(), 0U);
}

TEST_F(ProtocolMuxTest, AnswersAJunkLineAsABadHttp1Request) {
    // Four bytes that are neither `PRI ` nor a method: the mux would have called this HTTP/2 if
    // it matched the preface, so the answer says which version it picked. A `400` is the HTTP/1
    // parser refusing the line, which is the verdict a peer can actually act on.
    const std::string response = raw_exchange(mux_->port(), "ZZZZ\r\n\r\n");
    ASSERT_FALSE(response.empty()) << "junk is still an answer, not a dropped connection";
    EXPECT_NE(response.find("400"), std::string::npos)
        << "the line was read as HTTP/1, which is what makes the mux a fallback and not a guess";
}

// A connection decided for a version whose server is absent is refused, and one whose server
// refuses the handover does not stay counted as an open connection of that version.
TEST(ProtocolMuxAttachTest, RefusesAVersionWithoutAServerAndRollsBackAFailedAdoption) {
    {
        DefaultReactor reactor;
        ASSERT_TRUE(reactor.open().has_value());
        HttpServer http1(reactor);
        ProtocolMux mux(reactor);
        mux.use_http1(http1);
        ASSERT_TRUE(mux.start("127.0.0.1", 0).has_value());
        tinyrpc::test::ReactorLoop loop(reactor);
        const std::string response = raw_exchange(mux.port(), "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n");
        EXPECT_TRUE(response.empty());
        EXPECT_EQ(mux.http2_connection_count(), 0U);
        EXPECT_EQ(mux.refused_connection_count(), 1U);
        loop.stop();
        mux.stop();
        http1.stop();
    }
    {
        DefaultReactor reactor;
        ASSERT_TRUE(reactor.open().has_value());
        Http2Server http2(reactor);
        ProtocolMux mux(reactor);
        mux.use_http2(http2);
        ASSERT_TRUE(mux.start("127.0.0.1", 0).has_value());
        tinyrpc::test::ReactorLoop loop(reactor);
        const std::string response = raw_exchange(
            mux.port(), "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        EXPECT_TRUE(response.empty());
        EXPECT_EQ(mux.http1_connection_count(), 0U);
        EXPECT_EQ(mux.refused_connection_count(), 1U);
        loop.stop();
        mux.stop();
        http2.stop();
    }
    {
        DefaultReactor reactor;
        ASSERT_TRUE(reactor.open().has_value());
        Http2Server http2(reactor);
        ProtocolMux mux(reactor);
        mux.use_http2(http2);
        ASSERT_TRUE(mux.start("127.0.0.1", 0).has_value());
        // Attached after start() without prepare(): adopt() refuses, and the mux must drop the
        // count it raised before asking the server to take the connection.
        HttpServer unprepared(reactor);
        mux.use_http1(unprepared);
        tinyrpc::test::ReactorLoop loop(reactor);
        const std::string response = raw_exchange(
            mux.port(), "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        EXPECT_TRUE(response.empty());
        EXPECT_EQ(mux.http1_connection_count(), 0U);
        EXPECT_EQ(mux.refused_connection_count(), 1U);
        loop.stop();
        mux.stop();
        unprepared.stop();
        http2.stop();
    }
}

// The ALPN cases run once per provider this binary carries: the negotiation is the backend's,
// and both have to answer the same way for the mux to be provider independent.
TEST_F(ProtocolMuxTest, ChoosesByAlpnAcrossEveryProvider) {
    tinyrpc::test::CertificateFiles files;
    ASSERT_TRUE(files.ok());
    const auto providers = tinyrpc::tls::available_providers();
    if (providers.empty()) {
        GTEST_SKIP() << "this build linked no TLS provider";
    }
    for (std::string_view provider : providers) {
        SCOPED_TRACE(std::string(provider));

        DefaultReactor reactor;
        ASSERT_TRUE(reactor.open().has_value());

        auto server_settings = tinyrpc::test::server_settings(provider, files);
        server_settings.options.alpn = {"h2", "http/1.1"};
        const auto server_tls = tinyrpc::tls::make_context(server_settings);
        ASSERT_TRUE(server_tls.has_value());

        HttpServer h1(reactor);
        (void)h1.route(HttpMethod::GET, "/health", [](const HttpRequest&) {
            HttpResponse response;
            response.body = "http1-ok";
            return response;
        });
        Http2Server h2(reactor);
        h2.route("/echo/Echo", [](const GrpcRequest& request) {
            GrpcReply reply;
            reply.message = "http2:" + request.message;
            return reply;
        });
        ProtocolMux::Options options;
        options.transport_factory = tinyrpc::tls::make_transport_factory(server_tls.value());
        ProtocolMux mux(reactor, options);
        mux.use_http1(h1);
        mux.use_http2(h2);
        ASSERT_TRUE(mux.start("127.0.0.1", 0).has_value());
        tinyrpc::test::ReactorLoop loop(reactor);

        auto client_settings = tinyrpc::test::client_settings(provider, files);
        client_settings.options.alpn = {"h2"};
        const auto client_tls = tinyrpc::tls::make_context(client_settings);
        ASSERT_TRUE(client_tls.has_value());
        Client h2_client;
        h2_client.use_tls(client_tls.value());
        const Expected<void> connected = h2_client.connect("127.0.0.1", mux.port());
        ASSERT_TRUE(connected.has_value()) << tinyrpc::to_string(connected.error());
        EXPECT_EQ(h2_client.negotiated_protocol(), "h2");
        const auto result = h2_client.unary("/echo/Echo", BufferView(std::string_view("hi")));
        ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
        EXPECT_EQ(result.value().message, "http2:hi");

        auto http1_settings = tinyrpc::test::client_settings(provider, files);
        http1_settings.options.server_name = "localhost";
        http1_settings.options.alpn = {"http/1.1"};
        const auto http1_tls = tinyrpc::tls::make_context(http1_settings);
        ASSERT_TRUE(http1_tls.has_value());
        // The certificate names `localhost`, so the host stays a name; the budget is what has to
        // hold every address the name came with. Windows refuses the ::1 answer only about two
        // seconds after the SYN, where a Linux peer resets at once.
        HttpClientOptions http1_options;
        http1_options.connect_timeout_ms = 8000;
        HttpClient http1_client("localhost", mux.port(), http1_options, http1_tls.value());
        const auto response = http1_client.get("/health");
        ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
        EXPECT_EQ(response.value().body, "http1-ok");

        EXPECT_EQ(mux.http1_connection_count(), 1U)
            << "one connection per version, decided by ALPN";
        EXPECT_EQ(mux.http2_connection_count(), 1U);

        loop.stop();
        mux.stop();
        h1.stop();
        h2.stop();
    }
}

}  // namespace