// The mux is the one surface where TLS can be configured in the wrong place: it owns the
// listener and the handshake, so the arms it hands connections to must not also carry a record
// layer -- and one port cannot present two certificates.
//
// These cases first prove the assembly is enough to serve both versions over one socket, then
// pin the two configurations that used to be silently meaningless.

#include "gtest/gtest.h"

#include "tls_fixture.hpp"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "reactor_loop.hpp"
#include "scripted_transport.hpp"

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
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::http::HttpClient;
using tinyrpc::http::HttpClientOptions;
using tinyrpc::http::HttpMethod;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::HttpServer;
using tinyrpc::http::ProtocolMux;
using tinyrpc::http2::Http2Server;
using tinyrpc::tls::Assembly;
using tinyrpc::tls::make_assembly;

std::string_view first_provider() {
    const std::vector<std::string_view> providers = tinyrpc::tls::available_providers();
    return providers.empty() ? std::string_view{} : providers.front();
}

// An off assembly on failure, so a caller that ignores the result serves plaintext and the
// ASSERT in each case catches it.
Assembly server_assembly(const tinyrpc::test::CertificateFiles& files, std::string_view provider,
                         std::vector<std::string> alpn = {}) {
    tinyrpc::tls::TlsSettings settings = tinyrpc::test::server_settings(provider, files);
    settings.options.alpn = std::move(alpn);
    const auto assembly = make_assembly(settings);
    return assembly.has_value() ? assembly.value() : Assembly{};
}

// The dial side still takes a context until the client half of this work lands; the point here
// is where the *listener* takes its configuration from.
std::shared_ptr<tinyrpc::tls::Context> client_context(const tinyrpc::test::CertificateFiles& files,
                                                      std::string_view provider,
                                                      std::vector<std::string> alpn) {
    tinyrpc::tls::TlsSettings settings = tinyrpc::test::client_settings(provider, files);
    settings.options.alpn = std::move(alpn);
    const auto context = tinyrpc::tls::make_context(settings);
    return context.has_value() ? context.value() : nullptr;
}

TEST(MuxTlsWiringTest, ServesBothVersionsFromTheAssemblyAlone) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    tinyrpc::test::CertificateFiles files;
    ASSERT_TRUE(files.ok());

    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());

    // TLS is configured in exactly one place: the mux. Neither arm knows it is encrypted.
    ProtocolMux::Options options;
    options.tls = server_assembly(files, provider, {"h2", "http/1.1"});
    ASSERT_TRUE(options.tls.enabled()) << "the [tls] section did not resolve";

    HttpServer h1(reactor);
    (void)h1.route(HttpMethod::GET, "/health", [](const HttpRequest&) {
        HttpResponse response;
        response.body = "http1-ok";
        return response;
    });
    Http2Server h2(reactor);
    h2.route("/echo/Echo", [](const tinyrpc::http2::GrpcRequest& request) {
        tinyrpc::http2::GrpcReply reply;
        reply.message = "http2:" + request.message;
        return reply;
    });

    ProtocolMux mux(reactor, options);
    mux.use_http1(h1);
    mux.use_http2(h2);
    ASSERT_TRUE(mux.start("127.0.0.1", 0).has_value());
    tinyrpc::test::ReactorLoop loop(reactor);

    // ALPN still decides the version: the record layer sits below the decision, not above it.
    tinyrpc::http2::Client h2_client;
    const auto h2_tls = client_context(files, provider, {"h2"});
    ASSERT_NE(h2_tls, nullptr);
    h2_client.use_tls(h2_tls);
    const auto connected = h2_client.connect("127.0.0.1", mux.port());
    ASSERT_TRUE(connected.has_value()) << tinyrpc::to_string(connected.error());
    EXPECT_EQ(h2_client.negotiated_protocol(), "h2");
    const auto result = h2_client.unary("/echo/Echo", BufferView(std::string_view("hi")));
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(result.value().message, "http2:hi");

    const auto h1_tls = client_context(files, provider, {"http/1.1"});
    ASSERT_NE(h1_tls, nullptr);
    // `localhost` answers with both ::1 and 127.0.0.1 on some platforms, and an answer nothing
    // listens on costs the platform's own refusal before the next is tried: about two seconds on
    // Windows. The budget has to hold every answer the name came with.
    HttpClientOptions h1_options;
    h1_options.connect_timeout_ms = 8000;
    HttpClient h1_client("localhost", mux.port(), h1_options, h1_tls);
    const auto response = h1_client.get("/health");
    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response.value().body, "http1-ok");

    EXPECT_EQ(mux.http1_connection_count(), 1U);
    EXPECT_EQ(mux.http2_connection_count(), 1U);

    loop.stop();
    mux.stop();
    h1.stop();
    h2.stop();
}

TEST(MuxTlsWiringTest, RefusesTwoArmsThatBothCarryTls) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    tinyrpc::test::CertificateFiles files;
    ASSERT_TRUE(files.ok());

    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());

    HttpServer::Options h1_options;
    h1_options.tls = server_assembly(files, provider);
    ASSERT_TRUE(h1_options.tls.enabled());
    Http2Server::Options h2_options;
    h2_options.tls = server_assembly(files, provider);
    ASSERT_TRUE(h2_options.tls.enabled());

    HttpServer h1(reactor, h1_options);
    Http2Server h2(reactor, h2_options);
    ProtocolMux mux(reactor);
    mux.use_http1(h1);
    mux.use_http2(h2);

    // One listener, one handshake, one certificate: two arms that each expect to terminate TLS
    // is a configuration that could only ever serve one of them.
    const auto started = mux.start("127.0.0.1", 0);
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error(), tinyrpc::ErrorCode::INVALID_ARGUMENT);

    h1.stop();
    h2.stop();
}

TEST(MuxTlsWiringTest, AHttp2ArmOverTlsRefusesAPeerThatSettledOnNoProtocol) {
    // What an `http/1.1`-only client produces at this arm: the handshake completes, ALPN settles on
    // nothing, and the value handed to `adopt` is empty. On a plaintext arm the same empty string
    // means h2c; here it means the peer declined, and SETTINGS must not go out.
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    tinyrpc::test::CertificateFiles files;
    ASSERT_TRUE(files.ok());

    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());

    Http2Server::Options options;
    options.tls = server_assembly(files, provider);
    ASSERT_TRUE(options.tls.enabled()) << "the [tls] section did not resolve";
    Http2Server server(reactor, options);
    ASSERT_TRUE(server.prepare().has_value());

    auto scripted = std::make_unique<tinyrpc::test::ScriptedTransport>();
    std::unique_ptr<tinyrpc::Transport> transport = std::move(scripted);
    EXPECT_FALSE(server.adopt(transport, {}));
    EXPECT_EQ(server.connection_count(), 0U)
        << "a peer that negotiated nothing is not a connection";
    EXPECT_NE(transport, nullptr)
        << "a refused transport stays with the caller, as the contract says";
}

TEST(MuxTlsWiringTest, RefusesTlsOnTheMuxAndOnAnArm) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    tinyrpc::test::CertificateFiles files;
    ASSERT_TRUE(files.ok());

    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());

    ProtocolMux::Options mux_options;
    mux_options.tls = server_assembly(files, provider);
    ASSERT_TRUE(mux_options.tls.enabled());

    HttpServer::Options h1_options;
    h1_options.tls = server_assembly(files, provider);
    ASSERT_TRUE(h1_options.tls.enabled());

    HttpServer h1(reactor, h1_options);
    ProtocolMux mux(reactor, mux_options);
    mux.use_http1(h1);

    // TLS inside TLS: the arm would encrypt an already decrypted stream, which no peer can read.
    const auto started = mux.start("127.0.0.1", 0);
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error(), tinyrpc::ErrorCode::INVALID_ARGUMENT);

    h1.stop();
}

}  // namespace
