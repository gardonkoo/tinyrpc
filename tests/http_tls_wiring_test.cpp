// TLS wired the way a deployment wires it: one field on the surface's options.
//
// Before `#157` an operator had to reach for `make_transport_factory` and a context they built
// themselves, which meant the `[tls]` section they had already written governed nothing. These
// cases are the assertion that the section is enough: set `options.tls`, serve ciphertext, and
// change nothing else.

#include "gtest/gtest.h"

#include "tls_fixture.hpp"

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http/admin_server.hpp"
#include "tinyrpc/http/http_client.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/tls/assembly.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/net/tls/registry.hpp"
#include "tinyrpc/net/tls/tls_transport.hpp"

namespace tinyrpc::tls {
class Context;
}  // namespace tinyrpc::tls

namespace {

using tinyrpc::DefaultReactor;
using tinyrpc::http::AdminServer;
using tinyrpc::http::AdminServerOptions;
using tinyrpc::http::HttpClient;
using tinyrpc::http::HttpClientOptions;
using tinyrpc::http::HttpMethod;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::HttpServer;
using tinyrpc::metrics::Registry;
using tinyrpc::tls::Assembly;
using tinyrpc::tls::make_assembly;

std::string_view first_provider() {
    const std::vector<std::string_view> providers = tinyrpc::tls::available_providers();
    return providers.empty() ? std::string_view{} : providers.front();
}

// What a deployment gets from `make_assembly(document)`; an off assembly on failure so a caller
// that ignores the result serves plaintext rather than crashing, and the ASSERT below catches it.
Assembly server_assembly(const tinyrpc::test::CertificateFiles& files, std::string_view provider) {
    const auto assembly = make_assembly(tinyrpc::test::server_settings(provider, files));
    return assembly.has_value() ? assembly.value() : Assembly{};
}

// The dial side still takes a context until `#158`'s half of this work lands, so the client here
// is the old shape on purpose: this commit is about the listener's wiring.
std::shared_ptr<tinyrpc::tls::Context> client_context(const tinyrpc::test::CertificateFiles& files,
                                                      std::string_view provider) {
    const auto context =
        tinyrpc::tls::make_context(tinyrpc::test::client_settings(provider, files));
    return context.has_value() ? context.value() : nullptr;
}

TEST(HttpTlsWiringTest, ServesFromTheAssemblyAlone) {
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
    (void)server.route(HttpMethod::GET, "/health", [](const HttpRequest&) {
        HttpResponse response;
        response.body = "ok";
        return response;
    });
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{},
                      client_context(files, provider));
    const auto response = client.get("/health");
    if (!response.has_value()) {
        ADD_FAILURE() << "request failed with " << tinyrpc::to_string(response.error());
    } else {
        EXPECT_EQ(response->status, 200);
        EXPECT_EQ(response->body, "ok");
    }

    reactor.stop();
    loop.join();
    server.stop();
}

TEST(HttpTlsWiringTest, RefusesToStartWithBothARecordLayerAndAnAssembly) {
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
    ASSERT_TRUE(options.tls.enabled());
    // The legacy seam, set beside the section. Before `#157` this combination silently won over
    // `[tls] enabled = true`; now it is a startup error naming both.
    options.transport_factory = tinyrpc::tls::make_transport_factory(
        tinyrpc::tls::make_context(tinyrpc::test::server_settings(provider, files)).value());

    HttpServer server(reactor, options);
    const auto started = server.start("127.0.0.1", 0);
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error(), tinyrpc::ErrorCode::INVALID_ARGUMENT);
}

TEST(HttpTlsWiringTest, KeepsThePlaintextPathWhenTheAssemblyIsOff) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());

    // Default options: an off assembly, no factory. The plaintext path is byte for byte what it
    // was, which is the property that lets this ship without touching a single deployment.
    HttpServer server(reactor, HttpServer::Options{});
    (void)server.route(HttpMethod::GET, "/health", [](const HttpRequest&) {
        HttpResponse response;
        response.body = "ok";
        return response;
    });
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    HttpClient client("127.0.0.1", server.port());
    const auto response = client.get("/health");
    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->status, 200);

    reactor.stop();
    loop.join();
    server.stop();
}

TEST(AdminTlsWiringTest, ServesFromTheAssemblyAlone) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    tinyrpc::test::CertificateFiles files;
    ASSERT_TRUE(files.ok());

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
        ADD_FAILURE() << "admin request failed with " << tinyrpc::to_string(response.error());
    } else {
        EXPECT_EQ(response->status, 200);
        EXPECT_EQ(response->body, "ready");
    }

    reactor.stop();
    loop.join();
    admin.stop();
}

}  // namespace
