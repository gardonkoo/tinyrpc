// Verifies that the shipped examples/client.ini is loadable by the real INI
// parser and that every parsed value matches the key table in
// docs/config_spec.md.
#include "tinyrpc/config/ini.hpp"

#include <cstddef>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::config::IniDocument;

TEST(ExamplesConfigTest, LoadsClientIni) {
    const auto document =
        IniDocument::load_file(std::string(TINYRPC_SOURCE_DIR) + "/examples/client.ini");
    ASSERT_TRUE(document.has_value()) << tinyrpc::to_string(document.error());

    EXPECT_TRUE(document->has_section("client"));
    EXPECT_EQ(document->section_count(), 1U);
}

TEST(ExamplesConfigTest, ParsesEndpointKeys) {
    const auto document =
        IniDocument::load_file(std::string(TINYRPC_SOURCE_DIR) + "/examples/client.ini");
    ASSERT_TRUE(document.has_value()) << tinyrpc::to_string(document.error());

    const auto host = document->get("client", "host");
    ASSERT_TRUE(host.has_value());
    EXPECT_EQ(host.value(), "127.0.0.1");

    const auto port = document->get_int("client", "port");
    ASSERT_TRUE(port.has_value());
    EXPECT_EQ(port.value(), 9000);
}

TEST(ExamplesConfigTest, ParsesPoolAndTimeoutKeys) {
    const auto document =
        IniDocument::load_file(std::string(TINYRPC_SOURCE_DIR) + "/examples/client.ini");
    ASSERT_TRUE(document.has_value()) << tinyrpc::to_string(document.error());

    const auto max_connections = document->get_int("client", "max_connections");
    ASSERT_TRUE(max_connections.has_value());
    EXPECT_EQ(max_connections.value(), 16);

    const auto connect_timeout_ms = document->get_int("client", "connect_timeout_ms");
    ASSERT_TRUE(connect_timeout_ms.has_value());
    EXPECT_EQ(connect_timeout_ms.value(), 1000);

    const auto request_timeout_ms = document->get_int("client", "request_timeout_ms");
    ASSERT_TRUE(request_timeout_ms.has_value());
    EXPECT_EQ(request_timeout_ms.value(), 3000);

    const auto idle_timeout_ms = document->get_int("client", "idle_timeout_ms");
    ASSERT_TRUE(idle_timeout_ms.has_value());
    EXPECT_EQ(idle_timeout_ms.value(), 30000);
}

TEST(ExamplesConfigTest, RejectsUnknownKeyLookups) {
    const auto document =
        IniDocument::load_file(std::string(TINYRPC_SOURCE_DIR) + "/examples/client.ini");
    ASSERT_TRUE(document.has_value()) << tinyrpc::to_string(document.error());

    const auto missing = document->get("client", "not_a_real_key");
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error(), ErrorCode::CONFIG_KEY_NOT_FOUND);
}

}  // namespace
