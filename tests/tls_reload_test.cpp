// Reload as a test: a new configuration replaces the old one for the connections that follow, the
// ones already running keep the engine they were built with, and the three changes that are a
// restart rather than a reload are refused instead of half applied.
//
// `#156` proved the handle could outlive the value that built it. What it could not do is change:
// the settings and the context were two members of one value, so every copy a server held was a
// private, frozen pair. The snapshot is what makes them one thing to swap, and these cases are the
// assertions that keep it that way.

#include "gtest/gtest.h"

#include "tls_fixture.hpp"

#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/tls/assembly.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/net/tls/registry.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/net/tls/tls_options.hpp"

namespace {

// Rewrites one of the material files in place. The rotation cases below need the bytes on disk to
// change without changing the path, which is the whole difference between a reload and a restart.
bool overwrite(const std::string& path, std::string_view text) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) {
        return false;
    }
    file << text;
    return file.good();
}

using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::test::CertificateFiles;
using tinyrpc::tls::Assembly;
using tinyrpc::tls::make_assembly;
using tinyrpc::tls::Role;
using tinyrpc::tls::TlsSettings;

// The provider this binary carries, or a skip: a build without one has nothing to reload.
std::string_view first_provider() {
    const std::vector<std::string_view> providers = tinyrpc::tls::available_providers();
    return providers.empty() ? std::string_view{} : providers.front();
}

// A reload rebuilds the engine even when the configuration is identical. That is the property the
// next two cases lean on: a new context object means the swap happened, and the old one still being
// alive means an established connection would have kept working.
TEST(TlsReloadTest, PublishesANewEngineAndLeavesTheOldOneStanding) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    CertificateFiles files;
    ASSERT_TRUE(files.ok());

    const TlsSettings settings = tinyrpc::test::server_settings(provider, files);
    auto assembly = make_assembly(settings);
    ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());
    const std::shared_ptr<tinyrpc::tls::Context> before = assembly->context();
    const std::shared_ptr<const tinyrpc::tls::Factory> factory_before = assembly->factory();
    ASSERT_NE(before, nullptr);
    ASSERT_NE(factory_before, nullptr);

    ASSERT_TRUE(assembly->reload(settings).has_value());
    const std::shared_ptr<tinyrpc::tls::Context> after = assembly->context();
    ASSERT_NE(after, nullptr);
    EXPECT_NE(after.get(), before.get()) << "a reload has to build a new engine, not reuse one";
    EXPECT_NE(assembly->factory().get(), factory_before.get())
        << "the factory is part of the snapshot; a new context means a new factory";
    // Two owners, both outside the assembly: this test, and the factory that was published with the
    // old engine -- its closure captured the engine, which is what keeps an established connection
    // working after the handle moved on. A count of three would mean the new snapshot kept a
    // reference to the old engine, which is exactly what a swap must not do.
    EXPECT_EQ(before.use_count(), 2);
    EXPECT_EQ(factory_before.use_count(), 1);
    EXPECT_TRUE(assembly->enabled());
}

// One handle, eight surfaces. The copy a server holds and the copy the caller kept are the same
// configuration, so a reload through either is seen by both -- that is what makes "reload the
// process" a sentence with one meaning rather than five.
TEST(TlsReloadTest, ReloadsThroughAnyCopyOfTheSameAssembly) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    CertificateFiles files;
    ASSERT_TRUE(files.ok());

    const TlsSettings settings = tinyrpc::test::server_settings(provider, files);
    auto assembly = make_assembly(settings);
    ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());
    const std::shared_ptr<tinyrpc::tls::Context> before = assembly->context();
    ASSERT_NE(before, nullptr);

    Assembly handed_to_a_server = *assembly;
    ASSERT_TRUE(handed_to_a_server.reload(settings).has_value());

    EXPECT_NE(assembly->context().get(), before.get()) << "the caller's copy saw nothing";
    EXPECT_EQ(assembly->context().get(), handed_to_a_server.context().get())
        << "two copies of one handle are one configuration";
}

// On/off is not a reload. A listener that starts answering in the clear after a reload is a
// downgrade nobody asked for, and the two start-time decisions that would go stale with it --
// the admin plaintext gate and the mux's TLS-in-TLS check -- are computed once.
TEST(TlsReloadTest, RefusesAReloadThatWouldFlipTheSwitch) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    CertificateFiles files;
    ASSERT_TRUE(files.ok());

    TlsSettings disabled;
    auto assembly = make_assembly(disabled);
    ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());
    ASSERT_FALSE(assembly->enabled());

    const auto refused = assembly->reload(tinyrpc::test::server_settings(provider, files));
    ASSERT_FALSE(refused.has_value()) << "switching TLS on at runtime must not be a reload";
    EXPECT_EQ(refused.error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_FALSE(assembly->enabled());
}

// Side is not a reload either: every later accept would fail its role check, which is a listener
// that stops taking connections rather than one that changed its mind.
TEST(TlsReloadTest, RefusesAReloadThatWouldChangeTheSide) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    CertificateFiles files;
    ASSERT_TRUE(files.ok());

    const TlsSettings settings = tinyrpc::test::server_settings(provider, files);
    auto assembly = make_assembly(settings);
    ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());
    ASSERT_EQ(assembly->role(), Role::Server);

    TlsSettings other_side = settings;
    other_side.options.role = Role::Client;
    const auto refused = assembly->reload(other_side);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(assembly->role(), Role::Server);
}

// The provider is a build level choice, and `describe()` prints it. Reloading into a different one
// would leave the startup line describing something the process is not running.
TEST(TlsReloadTest, RefusesAReloadThatWouldChangeTheProvider) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    CertificateFiles files;
    ASSERT_TRUE(files.ok());

    const TlsSettings settings = tinyrpc::test::server_settings(provider, files);
    auto assembly = make_assembly(settings);
    ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());
    const std::string before = assembly->describe();

    TlsSettings elsewhere = settings;
    elsewhere.provider = "not-a-provider";
    const auto refused = assembly->reload(elsewhere);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(assembly->describe(), before);
}

// A disabled configuration is a value, so reloading one into an equal one is a legal no-op that
// never asks a provider for anything -- the plaintext half of the process keeps working.
TEST(TlsReloadTest, ReloadsADisabledConfigurationWithoutTouchingAProvider) {
    TlsSettings off;
    auto assembly = make_assembly(off);
    ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());
    ASSERT_FALSE(assembly->enabled());

    EXPECT_TRUE(assembly->reload(off).has_value());
    EXPECT_FALSE(assembly->enabled());
    EXPECT_EQ(assembly->context(), nullptr);
    EXPECT_EQ(assembly->factory(), nullptr);
    EXPECT_EQ(assembly->describe(), "tls=off");
}

// A reload driven by the files, not by a settings value. The configuration is unchanged; what
// changed is the byte content behind the path. An implementation that reused the engine, or cached
// the parsed material, would report success while continuing to serve the old certificate -- which
// is the failure mode that makes a 90-day rotation a 90-day outage.
TEST(TlsReloadTest, RereadsTheMaterialInsteadOfReusingTheEngineItHas) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    CertificateFiles files;
    ASSERT_TRUE(files.ok());

    const TlsSettings settings = tinyrpc::test::server_settings(provider, files);
    auto assembly = make_assembly(settings);
    ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());
    const std::shared_ptr<tinyrpc::tls::Context> before = assembly->context();
    ASSERT_NE(before, nullptr);

    // Valid PEM armour around something that is not a certificate: the provider has to actually
    // read and parse it, so a cached engine cannot pass this.
    ASSERT_TRUE(overwrite(files.certificate(),
                          "-----BEGIN CERTIFICATE-----\nbm90IGEgY2VydGlmaWNhdGU=\n"
                          "-----END CERTIFICATE-----\n"));
    const auto refused = assembly->reload_from_files();
    ASSERT_FALSE(refused.has_value()) << "a chain that does not parse must not be published";
    EXPECT_EQ(assembly->context().get(), before.get())
        << "the refused reload left the serving engine in place";
    EXPECT_TRUE(assembly->enabled()) << "a failed rotation must not leave the listener plaintext";

    ASSERT_TRUE(overwrite(files.certificate(), tinyrpc::test::kCertificate));
    ASSERT_TRUE(assembly->reload_from_files().has_value()) << "the restored chain has to reload";
    EXPECT_NE(assembly->context().get(), before.get())
        << "a reload builds a new engine, never reuses";
    EXPECT_TRUE(assembly->enabled());
}

// Nothing configured is still nothing: re-reading the files of a disabled configuration must not
// resolve a context out of nowhere, and must not turn into an error either. An interval trigger
// that reports a failure here would page an operator about a process that is behaving as
// configured.
TEST(TlsReloadTest, RereadsTheFilesOfADisabledConfigurationAsAPlaintextNoOp) {
    TlsSettings disabled;
    auto assembly = make_assembly(disabled);
    ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());
    ASSERT_FALSE(assembly->enabled());

    EXPECT_TRUE(assembly->reload_from_files().has_value());
    EXPECT_FALSE(assembly->enabled());
    EXPECT_EQ(assembly->context(), nullptr);
}

}  // namespace
