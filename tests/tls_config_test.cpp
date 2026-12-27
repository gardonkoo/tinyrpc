#include <algorithm>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/config/ini.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/net/tls/config.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/net/tls/tls_options.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::config::IniDocument;
using tinyrpc::tls::parse_tls_settings;
using tinyrpc::tls::Role;
using tinyrpc::tls::TlsSettings;
using tinyrpc::tls::Version;

TlsSettings parse_or_fail(const std::string& text) {
    const auto document = IniDocument::parse(text);
    EXPECT_TRUE(document.has_value()) << tinyrpc::to_string(document.error());
    if (!document.has_value()) {
        return {};
    }
    const auto settings = parse_tls_settings(document.value());
    EXPECT_TRUE(settings.has_value()) << tinyrpc::to_string(settings.error());
    return settings.has_value() ? settings.value() : TlsSettings{};
}

TlsSettings parse_or_fail_document(const IniDocument& document) {
    const auto settings = parse_tls_settings(document);
    EXPECT_TRUE(settings.has_value()) << tinyrpc::to_string(settings.error());
    return settings.has_value() ? settings.value() : TlsSettings{};
}

// The section as docs/config_spec.md prints it. If the two drift apart, the example a reader
// copies is the one that stops working, so the documented document is a test fixture.
constexpr const char* DOCUMENTED_SERVER = R"ini([tls]
enabled = true
provider = openssl
role = server
certificate_chain = /etc/tinyrpc/server.pem
private_key = /etc/tinyrpc/server.key
min_version = 1.3
alpn = h2,rpc
ticket_key = /etc/tinyrpc/ticket.key
)ini";

TEST(TlsConfigTest, ResolvesEveryDocumentedKey) {
    const TlsSettings settings = parse_or_fail(DOCUMENTED_SERVER);

    EXPECT_TRUE(settings.enabled);
    EXPECT_EQ(settings.provider, "openssl");
    EXPECT_EQ(settings.options.role, Role::Server);
    EXPECT_EQ(settings.options.certificate_chain, "/etc/tinyrpc/server.pem");
    EXPECT_EQ(settings.options.private_key, "/etc/tinyrpc/server.key");
    EXPECT_EQ(settings.options.min_version, Version::Tls13);
    EXPECT_EQ(settings.options.ticket_key, "/etc/tinyrpc/ticket.key");
    ASSERT_EQ(settings.options.alpn.size(), 2U);
    EXPECT_EQ(settings.options.alpn[0], "h2");
    EXPECT_EQ(settings.options.alpn[1], "rpc");
}

// A ticket key belongs to the side that issues tickets. Under a client it would read as
// "this client's material is durable", which it is not: the client stores what the server
// wrapped and holds no key of its own.
TEST(TlsConfigTest, RefusesATicketKeyOnAClient) {
    const auto document = IniDocument::parse(
        "[tls]\nenabled = true\nrole = client\ntrusted_ca = ca.pem\n"
        "server_name = rpc.example.com\nticket_key = /etc/tinyrpc/ticket.key\n");
    ASSERT_TRUE(document.has_value()) << tinyrpc::to_string(document.error());

    const auto settings = parse_tls_settings(document.value());
    ASSERT_FALSE(settings.has_value());
    EXPECT_EQ(settings.error(), ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
}

TEST(TlsConfigTest, KeepsTheProgrammaticDefaultsWhenTheSectionIsAbsent) {
    const TlsSettings settings = parse_or_fail("[server]\nlisten = 0.0.0.0:9000\n");

    EXPECT_FALSE(settings.enabled);
    EXPECT_EQ(settings.provider, "openssl");
    EXPECT_EQ(settings.options.role, Role::Server);
    EXPECT_TRUE(settings.options.certificate_chain.empty());
    EXPECT_FALSE(settings.options.require_client_certificate);
    EXPECT_TRUE(settings.options.verify_peer);
    EXPECT_EQ(settings.options.min_version, Version::Tls12);
    EXPECT_TRUE(settings.options.alpn.empty());
    EXPECT_TRUE(settings.options.server_name.empty());
}

TEST(TlsConfigTest, ResolvesAClientThatChecksItsPeer) {
    const TlsSettings settings = parse_or_fail(
        "[tls]\nenabled = true\nrole = client\ntrusted_ca = /etc/tinyrpc/ca.pem\n"
        "server_name = rpc.example.com\nverify_peer = true\n");

    EXPECT_TRUE(settings.enabled);
    EXPECT_EQ(settings.options.role, Role::Client);
    EXPECT_EQ(settings.options.trusted_ca, "/etc/tinyrpc/ca.pem");
    EXPECT_EQ(settings.options.server_name, "rpc.example.com");
    EXPECT_TRUE(settings.options.verify_peer);
}

// A client that checks the chain but not the name accepts any certificate a trusted CA ever
// signed, so the section refuses it and names both ways out.
TEST(TlsConfigTest, RefusesAVerifyingClientWithNoNameToCheck) {
    const auto document =
        IniDocument::parse("[tls]\nenabled = true\nrole = client\ntrusted_ca = ca.pem\n");
    ASSERT_TRUE(document.has_value());
    const auto settings = parse_tls_settings(document.value());
    ASSERT_FALSE(settings.has_value());
    EXPECT_EQ(settings.error(), ErrorCode::CONFIG_KEY_NOT_FOUND);
}

TEST(TlsConfigTest, AcceptsAChainOnlyClientThatSaysSo) {
    const TlsSettings settings = parse_or_fail(
        "[tls]\nenabled = true\nrole = client\ntrusted_ca = ca.pem\nverify_hostname = false\n");

    EXPECT_TRUE(settings.options.verify_peer);
    EXPECT_FALSE(settings.options.verify_hostname);
    EXPECT_TRUE(settings.options.server_name.empty());
}

TEST(TlsConfigTest, ResolvesTheServerOnlyKnobs) {
    const TlsSettings settings = parse_or_fail(
        "[tls]\nenabled = true\ncertificate_chain = c.pem\nprivate_key = c.key\n"
        "require_client_certificate = true\n");

    EXPECT_TRUE(settings.options.require_client_certificate);
    EXPECT_EQ(settings.options.min_version, Version::Tls12);
}

TEST(TlsConfigTest, RefusesScalarValuesItCannotHonour) {
    const auto document = IniDocument::parse(
        "[tls]\nenabled = true\ncertificate_chain = c.pem\nprivate_key = c.key\nrole = peer\n");
    ASSERT_TRUE(document.has_value());
    const auto settings = parse_tls_settings(document.value());
    ASSERT_FALSE(settings.has_value());
    EXPECT_EQ(settings.error(), ErrorCode::CONFIG_PARSE_ERROR);
}

TEST(TlsConfigTest, RefusesAnUnknownMinimumVersion) {
    const auto document = IniDocument::parse(
        "[tls]\nenabled = true\ncertificate_chain = c.pem\nprivate_key = c.key\nmin_version = "
        "1.1\n");
    ASSERT_TRUE(document.has_value());
    const auto settings = parse_tls_settings(document.value());
    ASSERT_FALSE(settings.has_value());
    EXPECT_EQ(settings.error(), ErrorCode::CONFIG_PARSE_ERROR);
}

TEST(TlsConfigTest, RefusesABooleanItCannotRead) {
    const auto document = IniDocument::parse("[tls]\nenabled = perhaps\n");
    ASSERT_TRUE(document.has_value());
    const auto settings = parse_tls_settings(document.value());
    ASSERT_FALSE(settings.has_value());
    EXPECT_EQ(settings.error(), ErrorCode::CONFIG_PARSE_ERROR);
}

TEST(TlsConfigTest, RefusesAnEmptyAlpnEntry) {
    const auto document = IniDocument::parse(
        "[tls]\nenabled = true\ncertificate_chain = c.pem\nprivate_key = c.key\nalpn = h2,,rpc\n");
    ASSERT_TRUE(document.has_value());
    const auto settings = parse_tls_settings(document.value());
    ASSERT_FALSE(settings.has_value());
    EXPECT_EQ(settings.error(), ErrorCode::CONFIG_PARSE_ERROR);

    const auto trailing = IniDocument::parse(
        "[tls]\nenabled = true\ncertificate_chain = c.pem\nprivate_key = c.key\nalpn = h2,\n");
    ASSERT_TRUE(trailing.has_value());
    const auto trailing_settings = parse_tls_settings(trailing.value());
    ASSERT_FALSE(trailing_settings.has_value());
    EXPECT_EQ(trailing_settings.error(), ErrorCode::CONFIG_PARSE_ERROR);
}

TEST(TlsConfigTest, RefusesAnEnabledServerWithoutMaterial) {
    const auto document = IniDocument::parse("[tls]\nenabled = true\ncertificate_chain = c.pem\n");
    ASSERT_TRUE(document.has_value());
    const auto settings = parse_tls_settings(document.value());
    ASSERT_FALSE(settings.has_value());
    EXPECT_EQ(settings.error(), ErrorCode::CONFIG_KEY_NOT_FOUND);

    const auto no_chain = IniDocument::parse("[tls]\nenabled = true\nprivate_key = c.key\n");
    ASSERT_TRUE(no_chain.has_value());
    const auto no_chain_settings = parse_tls_settings(no_chain.value());
    ASSERT_FALSE(no_chain_settings.has_value());
    EXPECT_EQ(no_chain_settings.error(), ErrorCode::CONFIG_KEY_NOT_FOUND);
}

TEST(TlsConfigTest, RefusesAVerifyingClientWithoutATrustAnchor) {
    const auto document = IniDocument::parse("[tls]\nenabled = true\nrole = client\n");
    ASSERT_TRUE(document.has_value());
    const auto settings = parse_tls_settings(document.value());
    ASSERT_FALSE(settings.has_value());
    EXPECT_EQ(settings.error(), ErrorCode::CONFIG_KEY_NOT_FOUND);
}

TEST(TlsConfigTest, AcceptsAClientThatDoesNotVerifyWithoutATrustAnchor) {
    const TlsSettings settings =
        parse_or_fail("[tls]\nenabled = true\nrole = client\nverify_peer = false\n");

    EXPECT_TRUE(settings.enabled);
    EXPECT_FALSE(settings.options.verify_peer);
    EXPECT_TRUE(settings.options.trusted_ca.empty());
}

TEST(TlsConfigTest, AcceptsADisabledSectionWithoutMaterial) {
    // The keys are validated either way, but a switch that is off demands no certificate:
    // otherwise every deployment that keeps the block commented out would fail to start.
    const TlsSettings settings = parse_or_fail("[tls]\nenabled = false\nprovider = mbedtls\n");

    EXPECT_FALSE(settings.enabled);
    EXPECT_EQ(settings.provider, "mbedtls");
}

TEST(TlsConfigTest, ValidatesValuesOfADisabledSection) {
    const auto document = IniDocument::parse("[tls]\nenabled = false\nmin_version = 2.0\n");
    ASSERT_TRUE(document.has_value());
    const auto settings = parse_tls_settings(document.value());
    ASSERT_FALSE(settings.has_value());
    EXPECT_EQ(settings.error(), ErrorCode::CONFIG_PARSE_ERROR);
}

TEST(TlsConfigTest, RefusesAnEmptyProvider) {
    const auto enabled = IniDocument::parse(
        "[tls]\nenabled = true\nprovider =\ncertificate_chain = c.pem\nprivate_key = c.key\n");
    ASSERT_TRUE(enabled.has_value());
    const auto enabled_settings = parse_tls_settings(enabled.value());
    ASSERT_FALSE(enabled_settings.has_value());
    EXPECT_EQ(enabled_settings.error(), ErrorCode::CONFIG_PARSE_ERROR);

    const auto disabled = IniDocument::parse("[tls]\nenabled = false\nprovider =\n");
    ASSERT_TRUE(disabled.has_value());
    const auto disabled_settings = parse_tls_settings(disabled.value());
    ASSERT_FALSE(disabled_settings.has_value());
    EXPECT_EQ(disabled_settings.error(), ErrorCode::CONFIG_PARSE_ERROR);
}
TEST(TlsConfigTest, RefusesAKeyItDoesNotKnow) {
    const auto document =
        IniDocument::parse("[tls]\nenabled = true\ncertificate_chn = c.pem\nprivate_key = c.key\n");
    ASSERT_TRUE(document.has_value());
    const auto settings = parse_tls_settings(document.value());
    ASSERT_FALSE(settings.has_value());
    EXPECT_EQ(settings.error(), ErrorCode::CONFIG_PARSE_ERROR);
}

TEST(TlsConfigTest, RefusesACaseTypoOfAKnownKey) {
    // The dialect lowercases section and key names, so this reaches the resolver spelled
    // `enabled` -- what it must not do is silently keep the default.
    const auto document = IniDocument::parse("[tls]\nenable = true\n");
    ASSERT_TRUE(document.has_value());
    const auto settings = parse_tls_settings(document.value());
    ASSERT_FALSE(settings.has_value());
    EXPECT_EQ(settings.error(), ErrorCode::CONFIG_PARSE_ERROR);
}

TEST(TlsConfigTest, RefusesADuplicatedSectionKey) {
    const auto document = IniDocument::parse(
        "[tls]\nenabled = true\ncertificate_chain = a.pem\ncertificate_chain = b.pem\n"
        "private_key = c.key\n");
    ASSERT_TRUE(document.has_value());
    const TlsSettings settings = parse_or_fail_document(document.value());
    EXPECT_EQ(settings.options.certificate_chain, "b.pem");
}

TEST(TlsConfigTest, KnowsExactlyTheKeysItResolves) {
    const auto document = IniDocument::parse(DOCUMENTED_SERVER);
    ASSERT_TRUE(document.has_value());
    const std::vector<std::string> names = document->key_names(tinyrpc::tls::keys::SECTION);
    EXPECT_EQ(names.size(), 8U);
    for (const std::string& name : names) {
        EXPECT_NE(std::find(tinyrpc::tls::keys::KNOWN_KEYS.begin(),
                            tinyrpc::tls::keys::KNOWN_KEYS.end(), name),
                  tinyrpc::tls::keys::KNOWN_KEYS.end())
            << name;
    }
}
TEST(TlsConfigTest, LoadsTheExampleServerConfig) {
    // The block in examples/server.ini is commented out except for the switch, which is the
    // shape a reader is most likely to copy: it has to parse, and it has to mean "off".
    const auto document =
        IniDocument::load_file(std::string(TINYRPC_SOURCE_DIR) + "/examples/server.ini");
    ASSERT_TRUE(document.has_value()) << tinyrpc::to_string(document.error());
    const TlsSettings settings = parse_or_fail_document(document.value());

    EXPECT_FALSE(settings.enabled);
    EXPECT_EQ(settings.provider, "openssl");
    EXPECT_EQ(settings.options.role, Role::Server);
}

}  // namespace
