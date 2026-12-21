// The HTTP plane over a record layer, both directions: the admin server serving TLS and the
// client dialling it. The point is that the seam is below the parser -- routes, keep-alive
// and framing are the same code as plaintext -- so these cases assert HTTP semantics, not
// TLS details.
//
// Every provider this binary carries is exercised, so a build with both backends proves the
// choice stays a run time one here too.
#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "tls_fixture.hpp"

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http/admin_server.hpp"
#include "tinyrpc/http/http_client.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/tls/assembly.hpp"
#include "tinyrpc/net/tls/registry.hpp"
#include "tinyrpc/net/tls/tls_transport.hpp"

namespace {

using tinyrpc::DefaultReactor;
using tinyrpc::Expected;
using tinyrpc::http::AdminServer;
using tinyrpc::http::AdminServerOptions;
using tinyrpc::http::HttpClient;
using tinyrpc::http::HttpClientOptions;
using tinyrpc::http::HttpMethod;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::HttpServer;
using tinyrpc::metrics::Registry;

std::shared_ptr<tinyrpc::tls::Context> server_context(const tinyrpc::test::CertificateFiles& files,
                                                      std::string_view provider) {
    const auto context =
        tinyrpc::tls::make_context(tinyrpc::test::server_settings(provider, files));
    return context.has_value() ? context.value() : nullptr;
}

// What a deployment has after `make_assembly(document)`: an off assembly on failure, so a
// caller that ignores the result serves plaintext and the ASSERT below catches it.
tinyrpc::tls::Assembly server_assembly(const tinyrpc::test::CertificateFiles& files,
                                       std::string_view provider) {
    const auto assembly =
        tinyrpc::tls::make_assembly(tinyrpc::test::server_settings(provider, files));
    return assembly.has_value() ? assembly.value() : tinyrpc::tls::Assembly{};
}

std::shared_ptr<tinyrpc::tls::Context> client_context(const tinyrpc::test::CertificateFiles& files,
                                                      std::string_view provider) {
    const auto context =
        tinyrpc::tls::make_context(tinyrpc::test::client_settings(provider, files));
    return context.has_value() ? context.value() : nullptr;
}

// One request over the record layer: the client dials, the handshake runs inside the first
// write, the response comes back through the same transport.
TEST(HttpTlsTest, CarriesARequestOverEveryProvider) {
    tinyrpc::test::CertificateFiles files;
    ASSERT_TRUE(files.ok());

    for (std::string_view provider : tinyrpc::tls::available_providers()) {
        SCOPED_TRACE(std::string(provider));

        DefaultReactor reactor;
        ASSERT_TRUE(reactor.open().has_value());

        const auto server_tls = server_context(files, provider);
        ASSERT_TRUE(server_tls != nullptr);
        HttpServer::Options options;
        options.transport_factory = tinyrpc::tls::make_transport_factory(server_tls);
        HttpServer server(reactor, options);
        (void)server.route(HttpMethod::GET, "/health", [](const HttpRequest&) {
            HttpResponse response;
            response.body = "ok";
            return response;
        });
        ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
        std::thread loop([&reactor] { (void)reactor.run(); });

        const auto client_tls = client_context(files, provider);
        ASSERT_TRUE(client_tls != nullptr);
        HttpClient client("127.0.0.1", server.port(), HttpClientOptions{}, client_tls);
        const auto response = client.get("/health");
        if (!response.has_value()) {
            ADD_FAILURE() << "request over TLS failed with "
                          << tinyrpc::to_string(response.error());
        } else {
            EXPECT_EQ(response->status, 200);
            EXPECT_EQ(response->body, "ok");
        }

        reactor.stop();
        loop.join();
        server.stop();
    }
}

// Keep-alive across TLS: the record layer owes ciphertext between requests, and a client
// that reused the socket without accounting for that would read a half written record.
TEST(HttpTlsTest, ReusesAConnectionAcrossRequests) {
    tinyrpc::test::CertificateFiles files;
    ASSERT_TRUE(files.ok());

    for (std::string_view provider : tinyrpc::tls::available_providers()) {
        SCOPED_TRACE(std::string(provider));

        DefaultReactor reactor;
        ASSERT_TRUE(reactor.open().has_value());

        const auto server_tls = server_context(files, provider);
        ASSERT_TRUE(server_tls != nullptr);
        HttpServer::Options options;
        options.transport_factory = tinyrpc::tls::make_transport_factory(server_tls);
        HttpServer server(reactor, options);
        (void)server.route(HttpMethod::GET, "/health", [](const HttpRequest&) {
            HttpResponse response;
            response.body = "ok";
            return response;
        });
        ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
        std::thread loop([&reactor] { (void)reactor.run(); });

        const auto client_tls = client_context(files, provider);
        ASSERT_TRUE(client_tls != nullptr);
        HttpClient client("127.0.0.1", server.port(), HttpClientOptions{}, client_tls);
        ASSERT_TRUE(client.get("/health").has_value());
        ASSERT_TRUE(client.get("/health").has_value());
        EXPECT_EQ(client.reused_request_count(), 1U);

        reactor.stop();
        loop.join();
        server.stop();
    }
}

// Admin plane over TLS: /ready answers through the record layer, which is what makes a
// remote admin bind possible without the bearer token travelling in clear.
TEST(AdminTlsTest, ServesReadinessOverEveryProvider) {
    tinyrpc::test::CertificateFiles files;
    ASSERT_TRUE(files.ok());

    for (std::string_view provider : tinyrpc::tls::available_providers()) {
        SCOPED_TRACE(std::string(provider));

        DefaultReactor reactor;
        ASSERT_TRUE(reactor.open().has_value());
        Registry registry;

        AdminServerOptions options;
        options.tls = server_assembly(files, provider);
        ASSERT_TRUE(options.tls.enabled());
        AdminServer admin(reactor, registry, options);
        ASSERT_TRUE(admin.start("127.0.0.1", 0).has_value());
        std::thread loop([&reactor] { (void)reactor.run(); });

        HttpClient client("127.0.0.1", admin.port(), HttpClientOptions{},
                          client_context(files, provider));
        const auto response = client.get("/ready");
        if (!response.has_value()) {
            ADD_FAILURE() << "admin request over TLS failed with "
                          << tinyrpc::to_string(response.error());
        } else {
            EXPECT_EQ(response->status, 200);
            EXPECT_EQ(response->body, "ready");
        }

        reactor.stop();
        loop.join();
        admin.stop();
    }
}

// The failure mode that matters: a plaintext client against a TLS listener must not get an
// answer it can read. A downgrade here would be worse than an outage.
TEST(AdminTlsTest, RefusesAPlaintextClient) {
    tinyrpc::test::CertificateFiles files;
    ASSERT_TRUE(files.ok());

    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    Registry registry;

    AdminServerOptions options;
    std::string_view provider = tinyrpc::tls::available_providers().front();
    options.tls = server_assembly(files, provider);
    ASSERT_TRUE(options.tls.enabled());
    AdminServer admin(reactor, registry, options);
    ASSERT_TRUE(admin.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    HttpClientOptions timeouts;
    timeouts.read_timeout_ms = 500;
    HttpClient client("127.0.0.1", admin.port(), timeouts);
    const auto response = client.get("/ready");
    EXPECT_FALSE(response.has_value());

    reactor.stop();
    loop.join();
    admin.stop();
}

}  // namespace
