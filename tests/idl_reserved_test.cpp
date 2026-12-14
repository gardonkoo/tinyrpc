#include "tinyrpc/error_code.hpp"
#include "tinyrpc/idl/descriptor.hpp"
#include "tinyrpc/idl/parser.hpp"
#include "tinyrpc/idl/schema.hpp"

#include <gtest/gtest.h>

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::to_string;
using tinyrpc::idl::MessageDescriptor;
using tinyrpc::idl::parse_idl;
using tinyrpc::idl::Schema;

TEST(IdlReservedTest, SpansAndNamesReachTheDescriptor) {
    Schema schema;
    const auto parsed = parse_idl(R"IDL(
package demo.reserved;

message Kept {
    optional string name = 1;
    reserved 2, 9 to 11, 100 to max;
    reserved "removed", "also_removed";
}
)IDL",
                                  schema);
    ASSERT_TRUE(parsed) << to_string(parsed.error());

    const MessageDescriptor* message = schema.find_message("Kept");
    ASSERT_NE(message, nullptr);
    ASSERT_EQ(message->reserved_range_count, 3U);
    EXPECT_EQ(message->reserved_ranges[0].first, 2U);
    EXPECT_EQ(message->reserved_ranges[0].last, 2U);
    EXPECT_EQ(message->reserved_ranges[1].first, 9U);
    EXPECT_EQ(message->reserved_ranges[1].last, 11U);
    EXPECT_EQ(message->reserved_ranges[2].first, 100U);
    EXPECT_TRUE(message->is_reserved_number(10U));
    EXPECT_TRUE(message->is_reserved_number(500U));
    EXPECT_FALSE(message->is_reserved_number(12U));
    ASSERT_EQ(message->reserved_name_count, 2U);
    EXPECT_TRUE(message->is_reserved_name("removed"));
    EXPECT_FALSE(message->is_reserved_name("name"));
}

TEST(IdlReservedTest, AFieldOnAReservedNumberIsRefused) {
    Schema schema;
    const auto parsed = parse_idl(R"IDL(
package demo.reserved;

message Kept {
    reserved 3;
    optional string name = 3;
}
)IDL",
                                  schema);
    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error(), ErrorCode::IDL_RESERVED_CONFLICT);
    EXPECT_EQ(schema.message_count(), 0U);
}

TEST(IdlReservedTest, AFieldWithAReservedNameIsRefused) {
    Schema schema;
    const auto parsed = parse_idl(R"IDL(
package demo.reserved;

message Kept {
    reserved "name";
    optional string name = 1;
}
)IDL",
                                  schema);
    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error(), ErrorCode::IDL_RESERVED_CONFLICT);
}

TEST(IdlReservedTest, AOneofNamedLikeARetiredFieldIsRefused) {
    Schema schema;
    const auto parsed = parse_idl(R"IDL(
package demo.reserved;

message Kept {
    reserved "choice";
    oneof choice {
        string text = 1;
    }
}
)IDL",
                                  schema);
    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error(), ErrorCode::IDL_RESERVED_CONFLICT);
}

TEST(IdlReservedTest, OverlappingSpansAreRefused) {
    Schema schema;
    const auto parsed = parse_idl(R"IDL(
package demo.reserved;

message Kept {
    reserved 4 to 8, 7;
    optional string name = 1;
}
)IDL",
                                  schema);
    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error(), ErrorCode::IDL_RESERVED_CONFLICT);
}

TEST(IdlReservedTest, ADegenerateSpanIsRefused) {
    Schema schema;
    const auto parsed = parse_idl(R"IDL(
package demo.reserved;

message Kept {
    reserved 9 to 4;
    optional string name = 1;
}
)IDL",
                                  schema);
    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error(), ErrorCode::IDL_INVALID_FIELD_NUMBER);
}

TEST(IdlReservedTest, ASpanOutsideTheFieldSpaceIsRefused) {
    Schema schema;
    const auto parsed = parse_idl(R"IDL(
package demo.reserved;

message Kept {
    reserved 0;
    optional string name = 1;
}
)IDL",
                                  schema);
    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error(), ErrorCode::IDL_INVALID_FIELD_NUMBER);
}

TEST(IdlReservedTest, NumbersAndNamesCannotBeMixedInOneStatement) {
    Schema schema;
    const auto parsed = parse_idl(R"IDL(
package demo.reserved;

message Kept {
    reserved 2, "name";
    optional string name = 1;
}
)IDL",
                                  schema);
    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error(), ErrorCode::IDL_SYNTAX_ERROR);
}

TEST(IdlReservedTest, AnEnumReservesBothPolarities) {
    Schema schema;
    const auto parsed = parse_idl(R"IDL(
package demo.reserved;

enum State {
    reserved -3 to -1, 5;
    reserved "GONE";
    OK = 0;
    FAILED = 1;
}
)IDL",
                                  schema);
    ASSERT_TRUE(parsed) << to_string(parsed.error());

    const auto* enumeration = schema.find_enum("State");
    ASSERT_NE(enumeration, nullptr);
    ASSERT_EQ(enumeration->reserved_range_count, 2U);
    EXPECT_EQ(enumeration->reserved_ranges[0].first, -3);
    EXPECT_EQ(enumeration->reserved_ranges[0].last, -1);
    EXPECT_EQ(enumeration->reserved_ranges[1].first, 5);
    EXPECT_TRUE(enumeration->is_reserved_number(-2));
    EXPECT_TRUE(enumeration->is_reserved_name("GONE"));
    EXPECT_FALSE(enumeration->is_reserved_number(1));
}

TEST(IdlReservedTest, AnEnumValueOnAReservedNumberIsRefused) {
    Schema schema;
    const auto parsed = parse_idl(R"IDL(
package demo.reserved;

enum State {
    reserved 7;
    OK = 7;
}
)IDL",
                                  schema);
    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error(), ErrorCode::IDL_RESERVED_CONFLICT);
}

}  // namespace