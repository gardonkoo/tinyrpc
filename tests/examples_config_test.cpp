// Verifies that the shipped examples/client.ini is loadable by the real INI
// parser and that every parsed value matches the key table in
// docs/config_spec.md. The server sample gets the same treatment, including the
// [trace] section, because a sample that no longer parses into the documented
// options is a documentation bug that a reader would hit before any test does.
#include "tinyrpc/config/ini.hpp"

#include <gtest/gtest.h>
#include <string>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/trace/config.hpp"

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

TEST(ExamplesServerConfigTest, LoadsServerIni) {
    const auto document =
        IniDocument::load_file(std::string(TINYRPC_SOURCE_DIR) + "/examples/server.ini");
    ASSERT_TRUE(document.has_value()) << tinyrpc::to_string(document.error());

    EXPECT_TRUE(document->has_section("server"));
    EXPECT_TRUE(document->has_section("thread_pool"));
    EXPECT_TRUE(document->has_section("log"));
    EXPECT_TRUE(document->has_section("trace"));
}

// A file written against a build that still shipped the memory pool has to keep loading:
// the INI layer has no section whitelist, so an unknown section is data, not an error.
TEST(ExamplesServerConfigTest, StillLoadsAFileThatCarriesTheRetiredMemoryPoolSection) {
    const std::string text =
        "[server]\n"
        "listen = 0.0.0.0:9000\n"
        "\n"
        "[memory_pool]\n"
        "block_size = 4096\n"
        "max_blocks = 65536\n";
    const auto document = IniDocument::parse(text);
    ASSERT_TRUE(document.has_value()) << tinyrpc::to_string(document.error());

    EXPECT_TRUE(document->has_section("server"));
    EXPECT_TRUE(document->has_section("memory_pool"));
    const auto blocks = document->get_int("memory_pool", "max_blocks");
    ASSERT_TRUE(blocks.has_value());
    EXPECT_EQ(blocks.value(), 65536);
}

TEST(ExamplesServerConfigTest, TraceSectionResolvesIntoTheDocumentedOptions) {
    const auto document =
        IniDocument::load_file(std::string(TINYRPC_SOURCE_DIR) + "/examples/server.ini");
    ASSERT_TRUE(document.has_value()) << tinyrpc::to_string(document.error());

    const auto options = tinyrpc::trace::parse_trace_options(document.value());
    ASSERT_TRUE(options.has_value()) << tinyrpc::to_string(options.error());

    // The sample ships with tracing off and no collector address: it has to start on a
    // machine where nothing listens on 4318.
    EXPECT_FALSE(options.value().enabled);
    EXPECT_TRUE(options.value().endpoint.empty());
    EXPECT_EQ(options.value().service_name, "tinyrpc-example");
    EXPECT_DOUBLE_EQ(options.value().sample_ratio, 1.0);
    EXPECT_EQ(options.value().batch_max_spans, tinyrpc::TRACE_BATCH_MAX_SPANS);
    EXPECT_EQ(options.value().batch_queue_max_spans, tinyrpc::TRACE_BATCH_QUEUE_MAX_SPANS);
    EXPECT_EQ(options.value().flush_interval_ms, tinyrpc::TRACE_BATCH_FLUSH_INTERVAL_MS);
}

}  // namespace
