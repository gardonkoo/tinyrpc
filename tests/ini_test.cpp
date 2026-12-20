#include "tinyrpc/config/ini.hpp"

#include <gtest/gtest.h>
#include <string>

#include "tinyrpc/error_code.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::config::IniDocument;

TEST(IniTest, ParsesSectionsAndKeys) {
    const auto document = IniDocument::parse(R"(
[server]
listen = 0.0.0.0:9000
max_connections = 65536

[log]
level = debug
)");
    ASSERT_TRUE(document.has_value());
    EXPECT_EQ(document->section_count(), 2U);
    EXPECT_TRUE(document->has_section("server"));
    EXPECT_TRUE(document->has_section("log"));
    EXPECT_FALSE(document->has_section("missing"));

    const auto listen = document->get("server", "listen");
    ASSERT_TRUE(listen.has_value());
    EXPECT_EQ(listen.value(), "0.0.0.0:9000");
    EXPECT_EQ(document->get_or("log", "level", "info"), "debug");
    EXPECT_EQ(document->get_or("log", "file", "stderr"), "stderr");
    EXPECT_TRUE(document->has_key("server", "max_connections"));
    EXPECT_FALSE(document->has_key("server", "missing"));
    EXPECT_EQ(document->key_count("server"), 2U);
}

TEST(IniTest, SkipsCommentsAndBlankLines) {
    const auto document = IniDocument::parse(
        "; leading comment\n"
        "# hash comment\n"
        "\n"
        "[server]\n"
        "; comment inside section\n"
        "  listen   =   127.0.0.1:1  \n"
        "\n");
    ASSERT_TRUE(document.has_value());
    const auto listen = document->get("server", "listen");
    ASSERT_TRUE(listen.has_value());
    EXPECT_EQ(listen.value(), "127.0.0.1:1");
}

TEST(IniTest, DuplicateKeyKeepsLaterValue) {
    const auto document = IniDocument::parse(
        "[log]\n"
        "level = info\n"
        "level = warn\n");
    ASSERT_TRUE(document.has_value());
    const auto level = document->get("log", "level");
    ASSERT_TRUE(level.has_value());
    EXPECT_EQ(level.value(), "warn");
    EXPECT_EQ(document->key_count("log"), 1U);
}

TEST(IniTest, HandlesCarriageReturnLineEndings) {
    const auto document = IniDocument::parse("[server]\r\nlisten = 127.0.0.1:2\r\n");
    ASSERT_TRUE(document.has_value());
    const auto listen = document->get("server", "listen");
    ASSERT_TRUE(listen.has_value());
    EXPECT_EQ(listen.value(), "127.0.0.1:2");
}

TEST(IniTest, RejectsMalformedLines) {
    EXPECT_FALSE(IniDocument::parse("listen 127.0.0.1:9000\n").has_value());
    EXPECT_FALSE(IniDocument::parse("[server\nlisten = 1\n").has_value());
    EXPECT_FALSE(IniDocument::parse("[server]\nlisten = 1\n[unclosed\n").has_value());
    EXPECT_FALSE(IniDocument::parse("[bad name]\nkey = 1\n").has_value());
}

TEST(IniTest, RejectsKeyBeforeSection) {
    const auto document = IniDocument::parse("listen = 127.0.0.1:1\n[server]\n");
    ASSERT_FALSE(document.has_value());
    EXPECT_EQ(document.error(), ErrorCode::CONFIG_PARSE_ERROR);
}

TEST(IniTest, ParsesIntegersAndBooleans) {
    const auto document = IniDocument::parse(
        "[server]\n"
        "port = 9000\n"
        "offset = -12\n"
        "enabled = yes\n"
        "disabled = OFF\n");
    ASSERT_TRUE(document.has_value());

    const auto port = document->get_int("server", "port");
    ASSERT_TRUE(port.has_value());
    EXPECT_EQ(port.value(), 9000);
    const auto offset = document->get_int("server", "offset");
    ASSERT_TRUE(offset.has_value());
    EXPECT_EQ(offset.value(), -12);

    const auto enabled = document->get_bool("server", "enabled");
    ASSERT_TRUE(enabled.has_value());
    EXPECT_TRUE(enabled.value());
    const auto disabled = document->get_bool("server", "disabled");
    ASSERT_TRUE(disabled.has_value());
    EXPECT_FALSE(disabled.value());
}

TEST(IniTest, RejectsInvalidNumbers) {
    const auto document = IniDocument::parse(
        "[server]\n"
        "port = 12abc\n"
        "huge = 99999999999999999999999999\n"
        "flag = maybe\n");
    ASSERT_TRUE(document.has_value());

    const auto port = document->get_int("server", "port");
    ASSERT_FALSE(port.has_value());
    EXPECT_EQ(port.error(), ErrorCode::CONFIG_PARSE_ERROR);

    const auto huge = document->get_int("server", "huge");
    ASSERT_FALSE(huge.has_value());
    EXPECT_EQ(huge.error(), ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);

    const auto flag = document->get_bool("server", "flag");
    ASSERT_FALSE(flag.has_value());
    EXPECT_EQ(flag.error(), ErrorCode::CONFIG_PARSE_ERROR);
}

TEST(IniTest, ParsesDoublesAndRejectsBadOnes) {
    const auto document = IniDocument::parse(
        "[trace]\n"
        "ratio = 0.25\n"
        "whole = 1\n"
        "exponent = 1e-3\n"
        "junk = 0.25x\n"
        "huge = 1e400\n"
        "empty =\n");
    ASSERT_TRUE(document.has_value());

    const auto ratio = document->get_double("trace", "ratio");
    ASSERT_TRUE(ratio.has_value());
    EXPECT_DOUBLE_EQ(ratio.value(), 0.25);

    // An integer spelling is a double as well: the accessor parses the value, not the
    // typography an operator happened to use.
    const auto whole = document->get_double("trace", "whole");
    ASSERT_TRUE(whole.has_value());
    EXPECT_DOUBLE_EQ(whole.value(), 1.0);

    const auto exponent = document->get_double("trace", "exponent");
    ASSERT_TRUE(exponent.has_value());
    EXPECT_DOUBLE_EQ(exponent.value(), 0.001);

    const auto junk = document->get_double("trace", "junk");
    ASSERT_FALSE(junk.has_value());
    EXPECT_EQ(junk.error(), ErrorCode::CONFIG_PARSE_ERROR);

    const auto huge = document->get_double("trace", "huge");
    ASSERT_FALSE(huge.has_value());
    EXPECT_EQ(huge.error(), ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);

    const auto empty = document->get_double("trace", "empty");
    ASSERT_FALSE(empty.has_value());
    EXPECT_EQ(empty.error(), ErrorCode::CONFIG_PARSE_ERROR);

    const auto missing = document->get_double("trace", "absent");
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error(), ErrorCode::CONFIG_KEY_NOT_FOUND);
}

TEST(IniTest, ReturnsKeyNotFoundForMissingEntries) {
    const auto document = IniDocument::parse("[server]\nport = 1\n");
    ASSERT_TRUE(document.has_value());

    const auto missing_section = document->get("client", "port");
    ASSERT_FALSE(missing_section.has_value());
    EXPECT_EQ(missing_section.error(), ErrorCode::CONFIG_KEY_NOT_FOUND);

    const auto missing_key = document->get("server", "host");
    ASSERT_FALSE(missing_key.has_value());
    EXPECT_EQ(missing_key.error(), ErrorCode::CONFIG_KEY_NOT_FOUND);
}

TEST(IniTest, EnforcesLineLengthLimit) {
    const std::string line = "[server]\nkey = " + std::string(2000, 'x') + "\n";
    const auto document = IniDocument::parse(line);
    ASSERT_FALSE(document.has_value());
    EXPECT_EQ(document.error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(IniTest, LoadsExampleServerConfig) {
    const auto document =
        IniDocument::load_file(std::string(TINYRPC_SOURCE_DIR) + "/examples/server.ini");
    ASSERT_TRUE(document.has_value()) << tinyrpc::to_string(document.error());

    const auto listen = document->get("server", "listen");
    ASSERT_TRUE(listen.has_value());
    EXPECT_EQ(listen.value(), "0.0.0.0:9000");

    const auto min_workers = document->get_int("thread_pool", "min_workers");
    ASSERT_TRUE(min_workers.has_value());
    EXPECT_EQ(min_workers.value(), 2);

    const auto console = document->get_bool("log", "console");
    ASSERT_TRUE(console.has_value());
    EXPECT_FALSE(console.value());
}

TEST(IniTest, ListsEveryKeyOfASectionInDocumentOrder) {
    const auto document =
        IniDocument::parse("[tls]\nenabled = true\nprovider = openssl\n[trace]\nenabled = false\n");
    ASSERT_TRUE(document.has_value());

    const auto tls_keys = document->key_names("tls");
    ASSERT_EQ(tls_keys.size(), 2U);
    EXPECT_EQ(tls_keys[0], "enabled");
    EXPECT_EQ(tls_keys[1], "provider");
    EXPECT_EQ(document->key_names("trace").size(), 1U);
}

TEST(IniTest, ReportsNoKeysForAnAbsentSection) {
    const auto document = IniDocument::parse("[server]\nport = 1\n");
    ASSERT_TRUE(document.has_value());
    EXPECT_TRUE(document->key_names("tls").empty());
}

}  // namespace
