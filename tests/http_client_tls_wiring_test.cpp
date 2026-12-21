// The two HTTP clients over the record layer, wired the way this issue asks for it: one assembly
// each, nothing else.
//
// Before this the dial side had only a context parameter, so `[tls] enabled = true` was invisible
// to a client even when the listener honoured it.

#include "gtest/gtest.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "reactor_loop.hpp"
#include "tls_fixture.hpp"

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http/http_client.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"
#include "tinyrpc/http/protocol_mux.hpp"
#include "tinyrpc/http2/client.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/tls/assembly.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/net/tls/registry.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/net/tls/tls_options.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::http::HttpClient;
using tinyrpc::http::HttpClientOptions;
using tinyrpc::http::HttpMethod;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::HttpServer;
using tinyrpc::tls::Assembly;
using tinyrpc::tls::make_assembly;

std::string_view first_provider() {
    const std::vector<std::string_view> providers = tinyrpc::tls::available_providers();
    return providers.empty() ? std::string_view{} : providers.front();
}

Assembly server_assembly(const tinyrpc::test::CertificateFiles& files, std::string_view provider,
                         std::vector<std::string> alpn = {}) {
    tinyrpc::tls::TlsSettings settings = tinyrpc::test::server_settings(provider, files);
    settings.options.alpn = std::move(alpn);
    const auto assembly = make_assembly(settings);
    return assembly.has_value() ? assembly.value() : Assembly{};
}

Assembly client_assembly(const tinyrpc::test::CertificateFiles& files, std::string_view provider,
                         std::vector<std::string> alpn = {}) {
    tinyrpc::tls::TlsSettings settings = tinyrpc::test::client_settings(provider, files);
    if (!alpn.empty()) {
        settings.options.alpn = std::move(alpn);
    }
    const auto assembly = make_assembly(settings);
    return assembly.has_value() ? assembly.value() : Assembly{};
}

HttpResponse health(const HttpRequest& /*request*/) {
    HttpResponse response;
    response.body = "h1-ok";
    return response;
}

TEST(HttpClientTlsWiringTest, DialsFromTheAssemblyAlone) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    tinyrpc::test::CertificateFiles files;
    ASSERT_TRUE(files.ok());

    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());

    HttpServer::Options options;
    options.tls = server_assembly(files, provider);
    ASSERT_TRUE(options.tls.enabled()) << "the [tls] section did not resolve";

    HttpServer server(reactor, options);
    ASSERT_TRUE(server.route(HttpMethod::GET, "/health", health).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    tinyrpc::test::ReactorLoop loop(reactor);

    HttpClient client("127.0.0.1", server.port());
    client.set_tls(client_assembly(files, provider));

    const auto response = client.get("/health");
    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response.value().body, "h1-ok");
}

TEST(HttpClientTlsWiringTest, TheHttp2ClientDialsFromTheAssemblyAlone) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    tinyrpc::test::CertificateFiles files;
    ASSERT_TRUE(files.ok());

    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());

    // The listener is the mux, because that is the shape the h2 arm is served in: it owns the
    // handshake and hands each arm an established stream.
    tinyrpc::http::ProtocolMux::Options options;
    options.tls = server_assembly(files, provider, {"h2"});
    ASSERT_TRUE(options.tls.enabled());

    tinyrpc::http2::Http2Server server(reactor);
    server.route("/echo/Echo", [](const tinyrpc::http2::GrpcRequest& request) {
        tinyrpc::http2::GrpcReply reply;
        reply.message = "h2:" + request.message;
        return reply;
    });
    tinyrpc::http::ProtocolMux mux(reactor, options);
    mux.use_http2(server);
    ASSERT_TRUE(mux.start("127.0.0.1", 0).has_value());
    tinyrpc::test::ReactorLoop loop(reactor);

    tinyrpc::http2::Client client;
    // ALPN is baked into the context this assembly builds, so naming `h2` here is what lets the
    // listener agree on the version.
    client.set_tls(client_assembly(files, provider, {"h2"}));

    const auto connected = client.connect("127.0.0.1", mux.port());
    ASSERT_TRUE(connected.has_value()) << tinyrpc::to_string(connected.error());
    EXPECT_EQ(client.negotiated_protocol(), "h2");
    const auto result = client.unary("/echo/Echo", BufferView(std::string_view("hi")));
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(result.value().message, "h2:hi");
}

// The same client against the listener on its own, with no mux in front of it. This used to hang
// until the request deadline expired: the connection queued its first frame before the handshake
// finished, and waiting on writability alone stopped the read side that the handshake needs to make
// any progress at all.
TEST(HttpClientTlsWiringTest, TheHttp2ClientDialsAStandaloneListener) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    tinyrpc::test::CertificateFiles files;
    ASSERT_TRUE(files.ok());

    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());

    tinyrpc::http2::Http2Server::Options options;
    options.tls = server_assembly(files, provider, {"h2"});
    ASSERT_TRUE(options.tls.enabled());

    tinyrpc::http2::Http2Server server(reactor, options);
    server.route("/echo/Echo", [](const tinyrpc::http2::GrpcRequest& request) {
        tinyrpc::http2::GrpcReply reply;
        reply.message = "standalone:" + request.message;
        return reply;
    });
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    tinyrpc::test::ReactorLoop loop(reactor);

    tinyrpc::http2::Client client;
    client.set_tls(client_assembly(files, provider, {"h2"}));

    const auto connected = client.connect("127.0.0.1", server.port());
    ASSERT_TRUE(connected.has_value()) << tinyrpc::to_string(connected.error());
    const auto result = client.unary("/echo/Echo", BufferView(std::string_view("hi")));
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(result.value().message, "standalone:hi");
}

TEST(HttpClientTlsWiringTest, RefusesADialWithBothARecordLayerAndAnAssembly) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    tinyrpc::test::CertificateFiles files;
    ASSERT_TRUE(files.ok());

    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    HttpServer server(reactor);
    ASSERT_TRUE(server.route(HttpMethod::GET, "/health", health).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    tinyrpc::test::ReactorLoop loop(reactor);

    const auto context =
        tinyrpc::tls::make_context(tinyrpc::test::client_settings(provider, files));
    ASSERT_TRUE(context.has_value());
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{}, context.value());
    client.set_tls(client_assembly(files, provider));

    // Two sources is refused before the handshake, for the same reason the listener refuses to
    // start with both: the client cannot tell which one the caller meant.
    const auto response = client.get("/health");
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::INVALID_ARGUMENT);
}

}  // namespace
