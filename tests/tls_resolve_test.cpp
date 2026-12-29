// One entry point, four decisions: on/off, which source governs, which side, and -- for a dial --
// which name. These cases exist because the eight surfaces that are about to call it were, until
// now, each answering a slightly different question: three ignored `enabled`, two took a bare
// `Context`, and the divergence is exactly how a live `[tls] enabled = true` came to mean
// plaintext.

#include "gtest/gtest.h"

#include "tls_fixture.hpp"

#include <string>
#include <string_view>
#include <vector>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/resolver.hpp"
#include "tinyrpc/net/tls/assembly.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/net/tls/registry.hpp"
#include "tinyrpc/net/tls/resolve.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/net/tls/tls_options.hpp"
#include "tinyrpc/util/internal/blocking.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::test::CertificateFiles;
using tinyrpc::tls::Assembly;
using tinyrpc::tls::Custom;
using tinyrpc::tls::Endpoint;
using tinyrpc::tls::make_assembly;
using tinyrpc::tls::resolve_tls;
using tinyrpc::tls::TlsSettings;

std::string_view first_provider() {
    const std::vector<std::string_view> providers = tinyrpc::tls::available_providers();
    return providers.empty() ? std::string_view{} : providers.front();
}

// A client configuration that trusts nothing and verifies nothing: the cases below are about which
// name an assembly is bound to, not about certificate validation, and a provider should not be
// asked to do chain work to answer that.
TlsSettings unnamed_client(std::string_view provider) {
    TlsSettings settings;
    settings.enabled = true;
    settings.provider = std::string(provider);
    settings.options.role = tinyrpc::tls::Role::Client;
    settings.options.verify_peer = false;
    settings.options.verify_hostname = false;
    return settings;
}

TEST(TlsResolveTest, HandsBackNothingWhenTheConfigurationIsOff) {
    // Not an error: a process without a [tls] section is a deployment, not a fault. The caller
    // takes its plaintext path and every surface keeps working.
    const Assembly assembly;
    const auto factory = resolve_tls(assembly, Custom{}, Endpoint::accept());
    ASSERT_TRUE(factory.has_value());
    EXPECT_EQ(factory.value(), nullptr);
}

TEST(TlsResolveTest, InstallsTheContextASurfaceStillPassesDirectly) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    CertificateFiles files;
    ASSERT_TRUE(files.ok());

    auto context = tinyrpc::tls::make_context(tinyrpc::test::server_settings(provider, files));
    ASSERT_TRUE(context.has_value()) << tinyrpc::to_string(context.error());

    // The bare-context seam, with no section configured: still served, one factory built here.
    const Assembly assembly;
    const auto factory =
        resolve_tls(assembly, Custom::from_context(context.value()), Endpoint::accept());
    ASSERT_TRUE(factory.has_value());
    EXPECT_NE(factory.value(), nullptr);
}

TEST(TlsResolveTest, RefusesToPickBetweenASectionAndAContext) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    CertificateFiles files;
    ASSERT_TRUE(files.ok());

    const TlsSettings settings = tinyrpc::test::server_settings(provider, files);
    auto assembly = make_assembly(settings);
    ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());
    auto context = tinyrpc::tls::make_context(settings);
    ASSERT_TRUE(context.has_value());

    // Both sources: refused rather than resolved, because "prefer the section" is the silent
    // override that made a configured listener serve plaintext.
    const auto factory =
        resolve_tls(assembly.value(), Custom::from_context(context.value()), Endpoint::accept());
    ASSERT_FALSE(factory.has_value());
    EXPECT_EQ(factory.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST(TlsResolveTest, RefusesAConfigurationOnTheWrongSide) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    CertificateFiles files;
    ASSERT_TRUE(files.ok());

    // A server configuration wired into a dial.
    auto server = make_assembly(tinyrpc::test::server_settings(provider, files));
    ASSERT_TRUE(server.has_value()) << tinyrpc::to_string(server.error());
    const auto dialed_with_server =
        resolve_tls(server.value(), Custom{}, Endpoint::connect("x.invalid"));
    ASSERT_FALSE(dialed_with_server.has_value());
    EXPECT_EQ(dialed_with_server.error(), ErrorCode::INVALID_ARGUMENT);

    // A client configuration wired into an accept.
    auto client = make_assembly(unnamed_client(provider));
    ASSERT_TRUE(client.has_value()) << tinyrpc::to_string(client.error());
    const auto accepted_with_client = resolve_tls(client.value(), Custom{}, Endpoint::accept());
    ASSERT_FALSE(accepted_with_client.has_value());
    EXPECT_EQ(accepted_with_client.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST(TlsResolveTest, ValidatesTheDialedNameAgainstTheOneTheEngineWasBuiltFor) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    TlsSettings settings = unnamed_client(provider);
    settings.options.server_name = "peer.example";

    auto assembly = make_assembly(settings);
    ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());
    ASSERT_NE(assembly->context(), nullptr);

    // The name is baked into the context at creation, so dialing another peer through this
    // assembly could only ever send the wrong SNI and verify against the wrong host.
    const auto elsewhere =
        resolve_tls(assembly.value(), Custom{}, Endpoint::connect("other.example"));
    ASSERT_FALSE(elsewhere.has_value());
    EXPECT_EQ(elsewhere.error(), ErrorCode::INVALID_ARGUMENT);

    const auto matching =
        resolve_tls(assembly.value(), Custom{}, Endpoint::connect("peer.example"));
    ASSERT_TRUE(matching.has_value());
    EXPECT_NE(matching.value(), nullptr);
}

TEST(TlsResolveTest, DialsAnyNameWhenTheConfigurationBoundNone) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    auto assembly = make_assembly(unnamed_client(provider));
    ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());

    // Nothing was promised at creation, so there is nothing to contradict.
    const auto factory =
        resolve_tls(assembly.value(), Custom{}, Endpoint::connect("anywhere.example"));
    ASSERT_TRUE(factory.has_value());
    EXPECT_NE(factory.value(), nullptr);
}

// Reaching a named peer by its address is the same peer, not a different one: the check asks
// whether the dialed address belongs to the name, not whether the two strings are equal.
TEST(TlsResolveTest, AssociatesADialedAddressWithTheNameItBelongsTo) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    // The case is only meaningful where the name this test uses actually answers with the loopback
    // address; a host whose `localhost` is IPv6-only would fail for a reason that has nothing to do
    // with the check.
    const auto localhost = tinyrpc::Resolver::resolve_once("localhost", 0);
    if (!localhost.has_value()) {
        GTEST_SKIP() << "this host does not resolve localhost";
    }
    bool loopback = false;
    for (const tinyrpc::Endpoint& endpoint : localhost.value()) {
        loopback = loopback || endpoint.address == "127.0.0.1";
    }
    if (!loopback) {
        GTEST_SKIP() << "this host's localhost does not answer with 127.0.0.1";
    }

    TlsSettings settings = unnamed_client(provider);
    settings.options.server_name = "localhost";

    auto assembly = make_assembly(settings);
    ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());

    const auto same_peer = resolve_tls(assembly.value(), Custom{}, Endpoint::connect("127.0.0.1"));
    ASSERT_TRUE(same_peer.has_value()) << tinyrpc::to_string(same_peer.error());

    // TEST-NET-1 belongs to no name anyone publishes, so this one is the other peer.
    const auto other_peer = resolve_tls(assembly.value(), Custom{}, Endpoint::connect("192.0.2.1"));
    ASSERT_FALSE(other_peer.has_value());
    EXPECT_EQ(other_peer.error(), ErrorCode::INVALID_ARGUMENT);
}

// An event-loop client cannot let the check resolve: resolution is a blocking call. The two
// answers it obtained off the loop are handed in, and the rule -- a common address is the same
// peer -- is applied to them with no lookup at all.
TEST(TlsResolveTest, DecidesTheAssociationFromAnswersWithoutResolving) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    TlsSettings settings = unnamed_client(provider);
    settings.options.server_name = "peer.example";
    auto assembly = make_assembly(settings);
    ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());
    const std::shared_ptr<const tinyrpc::tls::Snapshot> snapshot = assembly->snapshot();

    // Under the loop's rule a lookup is refused outright: a call that tried to resolve either
    // name would answer INVALID_ARGUMENT instead of deciding from the answers given.
    const ::tinyrpc::util::internal::BlockingForbiddenScope no_blocking;

    tinyrpc::tls::Association reaches;
    reaches.dialed = {tinyrpc::Endpoint{"10.0.0.7", 0}};
    reaches.named = {tinyrpc::Endpoint{"10.0.0.9", 0}, tinyrpc::Endpoint{"10.0.0.7", 0}};
    const auto wired = resolve_tls(snapshot, Custom{}, Endpoint::connect("10.0.0.7"), &reaches);
    ASSERT_TRUE(wired.has_value()) << tinyrpc::to_string(wired.error());
    EXPECT_NE(wired.value(), nullptr);

    tinyrpc::tls::Association elsewhere;
    elsewhere.dialed = {tinyrpc::Endpoint{"10.0.0.7", 0}};
    elsewhere.named = {tinyrpc::Endpoint{"10.0.0.9", 0}};
    const auto refused = resolve_tls(snapshot, Custom{}, Endpoint::connect("10.0.0.7"), &elsewhere);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST(TlsResolveTest, NamesWhatTheAssociationCheckNeedsResolved) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    TlsSettings settings = unnamed_client(provider);
    settings.options.server_name = "peer.example";
    auto assembly = make_assembly(settings);
    ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());
    const std::shared_ptr<const tinyrpc::tls::Snapshot> snapshot = assembly->snapshot();

    // Dialing an address against a configuration built for a name: the name has to be resolved
    // too, or the check has nothing to compare the address with.
    EXPECT_EQ(tinyrpc::tls::association_name(*snapshot, Endpoint::connect("10.0.0.7")),
              std::string_view("peer.example"));
    // Dialing the name itself, accepting, or carrying no configuration: nothing to ask for.
    EXPECT_EQ(tinyrpc::tls::association_name(*snapshot, Endpoint::connect("peer.example")),
              std::string_view{});
    EXPECT_EQ(tinyrpc::tls::association_name(*snapshot, Endpoint::accept()), std::string_view{});

    auto unnamed = make_assembly(unnamed_client(provider));
    ASSERT_TRUE(unnamed.has_value());
    EXPECT_EQ(tinyrpc::tls::association_name(*unnamed->snapshot(), Endpoint::connect("10.0.0.7")),
              std::string_view{});

    const Assembly disabled;
    EXPECT_EQ(tinyrpc::tls::association_name(*disabled.snapshot(), Endpoint::connect("10.0.0.7")),
              std::string_view{});
}

}  // namespace
