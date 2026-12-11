#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "tinyrpc/config/ini.hpp"
#include "tinyrpc/config/json.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::config::IniDocument;
using tinyrpc::config::JsonParser;
using tinyrpc::config::JsonValue;

TEST(IniDocumentTest, ReportsTheLimitsItEnforces) {
    const std::string too_big(tinyrpc::INI_MAX_FILE_SIZE + 1, 'a');
    EXPECT_EQ(IniDocument::parse(too_big).error(), ErrorCode::LIMIT_EXCEEDED);

    const std::string long_line(tinyrpc::INI_MAX_LINE_LENGTH + 1, 'a');
    EXPECT_EQ(IniDocument::parse(long_line).error(), ErrorCode::LIMIT_EXCEEDED);

    std::string many_sections;
    for (std::size_t index = 0; index <= tinyrpc::INI_MAX_SECTION_COUNT; ++index) {
        many_sections += "[s" + std::to_string(index) + "]\n";
    }
    EXPECT_EQ(IniDocument::parse(many_sections).error(), ErrorCode::CONFIG_PARSE_ERROR);

    std::string many_keys = "[section]\n";
    for (std::size_t index = 0; index <= tinyrpc::INI_MAX_KEY_COUNT_PER_SECTION; ++index) {
        many_keys += "k" + std::to_string(index) + " = 1\n";
    }
    EXPECT_EQ(IniDocument::parse(many_keys).error(), ErrorCode::CONFIG_PARSE_ERROR);

    EXPECT_EQ(IniDocument::parse("no_equals_sign\n").error(), ErrorCode::CONFIG_PARSE_ERROR);
}

TEST(IniDocumentTest, ReportsValuesItCannotConvert) {
    const auto parsed = IniDocument::parse(
        "[s]\ntext = abc\nhuge = 999999999999999999999\n"
        "flag = maybe\nrat = 1.2.3\n");
    ASSERT_TRUE(parsed.has_value());
    const IniDocument& document = parsed.value();

    EXPECT_EQ(document.get_int("s", "text").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(document.get_int("s", "huge").error(), ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
    EXPECT_EQ(document.get_bool("s", "flag").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(document.get_double("s", "rat").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(document.get_int("missing", "text").error(), ErrorCode::CONFIG_KEY_NOT_FOUND);
}

TEST(JsonParserTest, ReportsTheLimitsItEnforces) {
    const std::string too_big(tinyrpc::JSON_MAX_DOCUMENT_SIZE + 1, ' ');
    EXPECT_EQ(JsonParser::parse(too_big).error(), ErrorCode::LIMIT_EXCEEDED);

    std::string deep;
    for (std::size_t index = 0; index <= tinyrpc::JSON_MAX_RECURSION_DEPTH; ++index) {
        deep += '[';
    }
    EXPECT_EQ(JsonParser::parse(deep).error(), ErrorCode::LIMIT_EXCEEDED);

    std::string many_members = "{";
    for (std::size_t index = 0; index <= tinyrpc::JSON_MAX_OBJECT_MEMBERS; ++index) {
        if (index != 0) {
            many_members += ",";
        }
        many_members += "\"k" + std::to_string(index) + "\":1";
    }
    many_members += "}";
    EXPECT_EQ(JsonParser::parse(many_members).error(), ErrorCode::LIMIT_EXCEEDED);

    EXPECT_EQ(JsonParser::parse("{}trailing").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse("{\"a\":1,}").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse("[1,]").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse("\"unterminated").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse("\"\\u00zz\"").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse("1e").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse("-").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse("01").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse("tru").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse("nul").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(JsonParser::parse("{\"a\" 1}").error(), ErrorCode::CONFIG_PARSE_ERROR);
}

TEST(JsonParserTest, DecodesEscapesAndUnicode) {
    const auto parsed = JsonParser::parse("\"A\\u0041\\u00e9\\ud83d\\ude00\\n\\t\\\\\\/\"");
    ASSERT_TRUE(parsed.has_value());
    ASSERT_TRUE(parsed->is_string());
    const std::string_view text = parsed->as_string().value();
    EXPECT_EQ(text.substr(0, 2), "AA");
    // two byte, then four byte encoding of the escaped code points
    EXPECT_EQ(text.substr(2, 2), "\xC3\xA9");
    EXPECT_EQ(text.substr(4, 4), "\xF0\x9F\x98\x80");
    EXPECT_EQ(text.substr(8), "\n\t\\/");
}

TEST(JsonParserTest, ReportsAValueThatDoesNotFitAnInteger) {
    const auto overflow = JsonParser::parse("1e400");
    ASSERT_FALSE(overflow.has_value());
    EXPECT_EQ(overflow.error(), ErrorCode::CONFIG_PARSE_ERROR);

    // An integer literal that fits neither int64 nor a double keeps the
    // range error instead of collapsing into a parse error.
    const std::string wide(330, '9');
    const auto huge = JsonParser::parse(wide);
    ASSERT_FALSE(huge.has_value());
    EXPECT_EQ(huge.error(), ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
}

TEST(JsonParserTest, RejectsAccessThroughTheWrongType) {
    const auto object = JsonParser::parse("{\"a\":1,\"s\":\"x\"}");
    ASSERT_TRUE(object.has_value());
    EXPECT_EQ(object->as_int().error(), ErrorCode::CONFIG_TYPE_MISMATCH);
    EXPECT_EQ(object->as_bool().error(), ErrorCode::CONFIG_TYPE_MISMATCH);
    EXPECT_EQ(object->as_string().error(), ErrorCode::CONFIG_TYPE_MISMATCH);
    EXPECT_EQ(object->as_double().error(), ErrorCode::CONFIG_TYPE_MISMATCH);

    const JsonValue* member = object->find("s");
    ASSERT_NE(member, nullptr);
    EXPECT_EQ(member->as_int().error(), ErrorCode::CONFIG_TYPE_MISMATCH);
    EXPECT_EQ(object->find("missing"), nullptr);
    EXPECT_TRUE(object->contains("a"));
    EXPECT_FALSE(object->contains("b"));
    EXPECT_EQ(object->size(), 2U);
    ASSERT_NE(object->object_items(), nullptr);
    EXPECT_EQ(object->object_items()->size(), 2U);
    EXPECT_EQ(object->array_items(), nullptr);

    const auto array = JsonParser::parse("[1,2,3]");
    ASSERT_TRUE(array.has_value());
    ASSERT_NE(array->array_items(), nullptr);
    EXPECT_EQ(array->size(), 3U);
    EXPECT_EQ(array->find("a"), nullptr);

    const auto text = JsonParser::parse("\"abc\"");
    ASSERT_TRUE(text.has_value());
    EXPECT_EQ(text->size(), 3U);

    const auto null = JsonParser::parse("null");
    ASSERT_TRUE(null.has_value());
    EXPECT_EQ(null->size(), 0U);
    EXPECT_TRUE(null->is_null());
}

}  // namespace
