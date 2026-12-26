#include "tinyrpc/config/json.hpp"

#include <cstddef>
#include <string>

#include <gtest/gtest.h>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/util/internal/json_text.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::config::JsonParser;
using tinyrpc::config::JsonValue;

TEST(JsonTest, ParsesScalars) {
    const auto document = JsonParser::parse(
        R"({"enabled": true, "disabled": false, "count": 42, "offset": -7,
            "ratio": 0.5, "exponent": 1e3, "nothing": null})");
    ASSERT_TRUE(document.has_value());
    ASSERT_TRUE(document->is_object());
    EXPECT_EQ(document->size(), 7U);

    const auto enabled = document->find("enabled");
    ASSERT_NE(enabled, nullptr);
    ASSERT_TRUE(enabled->is_bool());
    EXPECT_TRUE(enabled->as_bool().value());

    const auto count = document->find("count");
    ASSERT_NE(count, nullptr);
    EXPECT_EQ(count->as_int().value(), 42);
    EXPECT_EQ(document->find("offset")->as_int().value(), -7);
    EXPECT_DOUBLE_EQ(document->find("ratio")->as_double().value(), 0.5);
    EXPECT_DOUBLE_EQ(document->find("exponent")->as_double().value(), 1000.0);
    EXPECT_TRUE(document->find("nothing")->is_null());
}

TEST(JsonTest, ParsesStringsAndEscapes) {
    const auto document =
        JsonParser::parse(R"({"path": "a\\b\"c\/d", "control": "\b\f\n\r\t", "plain": "hello"})");
    ASSERT_TRUE(document.has_value());
    EXPECT_EQ(document->find("path")->as_string().value(), "a\\b\"c/d");
    EXPECT_EQ(document->find("control")->as_string().value(), "\b\f\n\r\t");
    EXPECT_EQ(document->find("plain")->as_string().value(), "hello");
}

TEST(JsonTest, ParsesUnicodeEscapes) {
    const auto document = JsonParser::parse("{\"text\": \"\\u4f60\\u597d \\uD83D\\uDE00\"}");
    ASSERT_TRUE(document.has_value());
    // "ni hao" in UTF-8 followed by a surrogate pair for U+1F600.
    EXPECT_EQ(document->find("text")->as_string().value(),
              "\xE4\xBD\xA0\xE5\xA5\xBD \xF0\x9F\x98\x80");
}

TEST(JsonTest, RejectsBrokenUnicodeEscapes) {
    EXPECT_EQ(JsonParser::parse("{\"t\": \"\\u12\"}").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse("{\"t\": \"\\uZZZZ\"}").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse("{\"t\": \"\\uD83D\"}").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse("{\"t\": \"\\uDE00\"}").error(), ErrorCode::CONFIG_PARSE_ERROR);
}

TEST(JsonTest, RejectsAStringThatIsNotUtf8) {
    // A lone continuation byte, a truncated sequence, an overlong form, an encoded surrogate and
    // a code point past the last plane: five ways to hand the parser bytes that are not text.
    for (const std::string_view document :
         {std::string_view("{\"t\": \"\x80\"}"), std::string_view("{\"t\": \"\xE4\xBD\"}"),
          std::string_view("{\"t\": \"\xC0\xAF\"}"), std::string_view("{\"t\": \"\xED\xA0\x80\"}"),
          std::string_view("{\"t\": \"\xF4\x90\x80\x80\"}")}) {
        EXPECT_EQ(JsonParser::parse(document).error(), ErrorCode::CONFIG_PARSE_ERROR) << document;
    }
}

TEST(JsonTest, AcceptsMultibyteTextAsItArrives) {
    const auto document =
        JsonParser::parse("{\"t\": \"\xE4\xBD\xA0\xE5\xA5\xBD \xF0\x9F\x98\x80\"}");
    ASSERT_TRUE(document.has_value());
    EXPECT_EQ(document->find("t")->as_string().value(),
              "\xE4\xBD\xA0\xE5\xA5\xBD \xF0\x9F\x98\x80");
}

TEST(JsonTest, RejectsANulInAString) {
    // Legal JSON, and every consumer of this value treats the result as a C string: a NUL would
    // truncate the key or the value at the first one.
    EXPECT_EQ(JsonParser::parse("{\"t\": \"a\\u0000b\"}").error(), ErrorCode::CONFIG_PARSE_ERROR);
}

TEST(JsonTextTest, EscapesEveryControlByteAndReplacesBytesThatAreNotText) {
    std::string out;
    tinyrpc::util::internal::json_text::append_escaped(out, "a\b\f\x1f\"\\/z");
    EXPECT_EQ(out, "a\\u0008\\u000c\\u001f\\\"\\\\/z");

    // One replacement per byte that cannot start a sequence, so the marker says where it was.
    out.clear();
    tinyrpc::util::internal::json_text::append_escaped(out, "ok\x80ok");
    EXPECT_EQ(out, "ok\\ufffdok");

    // A sequence that is valid is copied whole rather than rebuilt byte by byte.
    out.clear();
    tinyrpc::util::internal::json_text::append_escaped(out, "\xE4\xBD\xA0");
    EXPECT_EQ(out, "\xE4\xBD\xA0");
}

TEST(JsonTest, ParsesNestedArraysAndObjects) {
    const auto document = JsonParser::parse(
        R"({"nodes": [{"host": "10.0.0.1", "port": 9000},
                       {"host": "10.0.0.2", "port": 9001}], "empty": []})");
    ASSERT_TRUE(document.has_value());
    const auto* nodes = document->find("nodes");
    ASSERT_NE(nodes, nullptr);
    ASSERT_TRUE(nodes->is_array());
    ASSERT_EQ(nodes->size(), 2U);
    EXPECT_EQ(nodes->at(0)->find("host")->as_string().value(), "10.0.0.1");
    EXPECT_EQ(nodes->at(1)->find("port")->as_int().value(), 9001);
    EXPECT_EQ(nodes->at(2), nullptr);
    EXPECT_EQ(document->find("empty")->size(), 0U);
}

TEST(JsonTest, RejectsMalformedDocuments) {
    EXPECT_EQ(JsonParser::parse("").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse("{} trailing").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse("{'a': 1}").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse("{a: 1}").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse(R"({"a": 1,})").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse("[1, 2,]").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse("01").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse("+1").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse("1.").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse("truthy").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse("\"unterminated").error(), ErrorCode::CONFIG_PARSE_ERROR);
}

TEST(JsonTest, EnforcesDepthLimit) {
    std::string document(20, '[');
    document += "1";
    document.append(20, ']');
    EXPECT_EQ(JsonParser::parse(document).error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(JsonTest, EnforcesStringLengthLimit) {
    const std::string document = "{\"text\": \"" + std::string(5000, 'a') + "\"}";
    EXPECT_EQ(JsonParser::parse(document).error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(JsonTest, EnforcesArrayElementLimit) {
    std::string document = "[";
    for (std::size_t index = 0; index < tinyrpc::JSON_MAX_ARRAY_ELEMENTS + 1; ++index) {
        if (index != 0) {
            document += ",";
        }
        document += "0";
    }
    document += "]";
    EXPECT_EQ(JsonParser::parse(document).error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(JsonTest, EnforcesDocumentSizeLimit) {
    const std::string document = "\"" + std::string(tinyrpc::JSON_MAX_DOCUMENT_SIZE, 'a') + "\"";
    EXPECT_EQ(JsonParser::parse(document).error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(JsonTest, ReportsTypeMismatchAndOutOfRange) {
    const auto document =
        JsonParser::parse(R"({"text": "9000", "big": 99999999999999999999999999, "ratio": 1.5})");
    ASSERT_TRUE(document.has_value());

    EXPECT_EQ(document->find("text")->as_int().error(), ErrorCode::CONFIG_TYPE_MISMATCH);
    EXPECT_EQ(document->find("text")->as_bool().error(), ErrorCode::CONFIG_TYPE_MISMATCH);
    EXPECT_EQ(document->find("big")->as_int().error(), ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
    EXPECT_EQ(document->find("ratio")->as_int().error(), ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
    EXPECT_DOUBLE_EQ(document->find("ratio")->as_double().value(), 1.5);
    EXPECT_EQ(document->find("missing"), nullptr);
    EXPECT_FALSE(document->contains("missing"));
}

TEST(JsonTest, DuplicateObjectKeyKeepsLaterValue) {
    const auto document = JsonParser::parse(R"({"level": "info", "level": "warn"})");
    ASSERT_TRUE(document.has_value());
    EXPECT_EQ(document->size(), 1U);
    EXPECT_EQ(document->find("level")->as_string().value(), "warn");
}

TEST(JsonTest, ParsesAdminConfigSnapshot) {
    const auto document = JsonParser::parse(R"({
        "version": 7,
        "log_level": "debug",
        "circuit_breaker": {"failure_threshold": 5, "isolation_window_ms": 2500},
        "rate_limit": {"requests_per_second": 1000, "burst": 2000},
        "allowed_hosts": ["10.0.0.1", "10.0.0.2"]
    })");
    ASSERT_TRUE(document.has_value());
    EXPECT_EQ(document->find("version")->as_int().value(), 7);
    EXPECT_EQ(document->find("log_level")->as_string().value(), "debug");
    const auto* breaker = document->find("circuit_breaker");
    ASSERT_NE(breaker, nullptr);
    EXPECT_EQ(breaker->find("failure_threshold")->as_int().value(), 5);
    EXPECT_EQ(breaker->find("isolation_window_ms")->as_int().value(), 2500);
    EXPECT_EQ(document->find("allowed_hosts")->size(), 2U);
}

}  // namespace
