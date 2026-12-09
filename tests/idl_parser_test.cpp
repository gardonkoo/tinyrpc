#include "tinyrpc/idl/field_type.hpp"
#include "tinyrpc/idl/parser.hpp"

#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/idl/binary_codec.hpp"
#include "tinyrpc/idl/descriptor.hpp"
#include "tinyrpc/idl/dynamic_message.hpp"
#include "tinyrpc/idl/schema.hpp"
#include "tinyrpc/util/buffer.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::ErrorCode;
using tinyrpc::idl::decode_message;
using tinyrpc::idl::DynamicMessage;
using tinyrpc::idl::encode_message;
using tinyrpc::idl::EnumDescriptor;
using tinyrpc::idl::FieldDescriptor;
using tinyrpc::idl::FieldLabel;
using tinyrpc::idl::FieldType;
using tinyrpc::idl::MessageDescriptor;
using tinyrpc::idl::parse_idl;
using tinyrpc::idl::Schema;
using tinyrpc::idl::ServiceDescriptor;

constexpr std::string_view TEST_SCHEMA = R"IDL(
package demo.echo;

// A request message.
message EchoRequest {
    required string text = 1;
    optional int32 count = 2;
    repeated string tags = 3;
    optional Meta meta = 4;
    repeated int32 numbers = 5 [packed = true];
    optional float ratio = 6;
    optional bytes blob = 7;
    optional State state = 8;
}

message Meta {
    optional string trace_id = 1;
    required int64 created_at = 2;
}

enum State {
    UNKNOWN = 0;
    RUNNING = 1;
    FAILED = -1;
}

service EchoService {
    rpc Echo (EchoRequest) returns (EchoResponse);
}

message EchoResponse {
    optional string text = 1;
    optional int32 code = 2;
}
)IDL";

ErrorCode parse_error(std::string_view source) {
    Schema schema;
    const auto result = parse_idl(source, schema);
    return result.has_value() ? ErrorCode::OK : result.error();
}

TEST(IdlParserTest, ParsesMessagesEnumsAndServices) {
    Schema schema;
    const auto result = parse_idl(TEST_SCHEMA, schema);
    ASSERT_TRUE(result.has_value()) << std::string(tinyrpc::to_string(result.error()));

    EXPECT_EQ(schema.package(), "demo.echo");
    ASSERT_EQ(schema.message_count(), 3U);

    const MessageDescriptor* request = schema.find_message("EchoRequest");
    ASSERT_NE(request, nullptr);
    ASSERT_EQ(request->field_count, 8U);

    const FieldDescriptor* text = request->find_field(1);
    ASSERT_NE(text, nullptr);
    EXPECT_EQ(text->name, "text");
    EXPECT_EQ(text->type, FieldType::STRING);
    EXPECT_EQ(text->label, FieldLabel::REQUIRED);

    const FieldDescriptor* count = request->find_field(2);
    ASSERT_NE(count, nullptr);
    EXPECT_EQ(count->type, FieldType::INT32);
    EXPECT_EQ(count->label, FieldLabel::OPTIONAL);

    const FieldDescriptor* tags = request->find_field(3);
    ASSERT_NE(tags, nullptr);
    EXPECT_EQ(tags->label, FieldLabel::REPEATED);

    const FieldDescriptor* meta = request->find_field(4);
    ASSERT_NE(meta, nullptr);
    EXPECT_EQ(meta->type, FieldType::MESSAGE);
    EXPECT_EQ(meta->message_type, schema.find_message("Meta"));

    const FieldDescriptor* numbers = request->find_field(5);
    ASSERT_NE(numbers, nullptr);
    EXPECT_TRUE(numbers->packed);
    EXPECT_TRUE(tinyrpc::idl::is_packable(numbers->type));

    const FieldDescriptor* ratio = request->find_field(6);
    ASSERT_NE(ratio, nullptr);
    EXPECT_EQ(ratio->type, FieldType::FLOAT);

    const FieldDescriptor* blob = request->find_field(7);
    ASSERT_NE(blob, nullptr);
    EXPECT_EQ(blob->type, FieldType::BYTES);

    const FieldDescriptor* state = request->find_field(8);
    ASSERT_NE(state, nullptr);
    EXPECT_EQ(state->type, FieldType::ENUM);

    const EnumDescriptor* enumeration = schema.find_enum("State");
    ASSERT_NE(enumeration, nullptr);
    ASSERT_EQ(enumeration->value_count, 3U);
    EXPECT_EQ(enumeration->values[0].name, "UNKNOWN");
    EXPECT_EQ(enumeration->values[0].number, 0);
    EXPECT_EQ(enumeration->values[2].name, "FAILED");
    EXPECT_EQ(enumeration->values[2].number, -1);

    const ServiceDescriptor* service = schema.find_service("EchoService");
    ASSERT_NE(service, nullptr);
    ASSERT_EQ(service->method_count, 1U);
    EXPECT_EQ(service->methods[0].name, "Echo");
    EXPECT_EQ(service->methods[0].request, request);
    EXPECT_EQ(service->methods[0].response, schema.find_message("EchoResponse"));
    EXPECT_EQ(service->find_method("Echo"), &service->methods[0]);
    EXPECT_EQ(service->find_method("Missing"), nullptr);
}

TEST(IdlParserTest, EncodesAndDecodesWithParsedDescriptors) {
    Schema schema;
    ASSERT_TRUE(parse_idl(TEST_SCHEMA, schema).has_value());

    const MessageDescriptor* request = schema.find_message("EchoRequest");
    const MessageDescriptor* meta_descriptor = schema.find_message("Meta");
    ASSERT_NE(request, nullptr);
    ASSERT_NE(meta_descriptor, nullptr);

    DynamicMessage message(request);
    message.mutable_field(1)->set_string("hello");
    message.mutable_field(2)->set_int64(3);

    message.mutable_field(3)->add_element().set_string("alpha");
    message.mutable_field(3)->add_element().set_string("beta");

    DynamicMessage& meta = message.mutable_field(4)->mutable_message(meta_descriptor);
    meta.mutable_field(1)->set_string("trace-1");
    meta.mutable_field(2)->set_int64(1700000000);

    message.mutable_field(5)->add_element().set_int64(7);
    message.mutable_field(5)->add_element().set_int64(-9);

    message.mutable_field(6)->set_double(0.5);
    message.mutable_field(7)->set_bytes(std::string("\x01\x02", 2));
    message.mutable_field(8)->set_int64(1);

    Buffer encoded;
    const auto encoded_result = encode_message(message, encoded);
    ASSERT_TRUE(encoded_result.has_value())
        << std::string(tinyrpc::to_string(encoded_result.error()));

    DynamicMessage decoded(request);
    const auto decoded_result = decode_message(encoded.view(), decoded);
    ASSERT_TRUE(decoded_result.has_value())
        << std::string(tinyrpc::to_string(decoded_result.error()));

    EXPECT_EQ(decoded.mutable_field(1)->as_string(), "hello");
    EXPECT_EQ(decoded.mutable_field(2)->as_int64(), 3);
    ASSERT_EQ(decoded.mutable_field(3)->element_count(), 2U);
    EXPECT_EQ(decoded.mutable_field(3)->element(1).as_string(), "beta");

    const DynamicMessage* meta_value = decoded.mutable_field(4)->message();
    ASSERT_NE(meta_value, nullptr);
    EXPECT_EQ(meta_value->find_field(1)->as_string(), "trace-1");
    EXPECT_EQ(meta_value->find_field(2)->as_int64(), 1700000000);

    ASSERT_EQ(decoded.mutable_field(5)->element_count(), 2U);
    EXPECT_EQ(decoded.mutable_field(5)->element(1).as_int64(), -9);
    EXPECT_FLOAT_EQ(static_cast<float>(decoded.mutable_field(6)->as_double()), 0.5F);
    EXPECT_EQ(decoded.mutable_field(7)->as_string(), std::string("\x01\x02", 2));
    EXPECT_EQ(decoded.mutable_field(8)->as_int64(), 1);
}

TEST(IdlParserTest, RejectsSyntaxErrors) {
    EXPECT_EQ(parse_error("message A { optional int32 a = 1 }"), ErrorCode::IDL_SYNTAX_ERROR);
    EXPECT_EQ(parse_error("message A { int32 a = 1; }"), ErrorCode::IDL_SYNTAX_ERROR);
    EXPECT_EQ(parse_error("/* never closed"), ErrorCode::IDL_SYNTAX_ERROR);
    EXPECT_EQ(parse_error("service S { rpc M (A) (B); }"), ErrorCode::IDL_SYNTAX_ERROR);
    EXPECT_EQ(parse_error("message A { optional int32 a = 1; "), ErrorCode::IDL_SYNTAX_ERROR);
    EXPECT_EQ(parse_error("unknown A {}"), ErrorCode::IDL_SYNTAX_ERROR);
}

TEST(IdlParserTest, RejectsSemanticErrors) {
    EXPECT_EQ(parse_error("message A { optional Missing value = 1; }"),
              ErrorCode::IDL_UNKNOWN_TYPE);
    EXPECT_EQ(parse_error("message A { optional int32 a = 1; optional int32 b = 1; }"),
              ErrorCode::IDL_DUPLICATE_FIELD);
    EXPECT_EQ(parse_error("message A { optional int32 a = 1; optional int32 a = 2; }"),
              ErrorCode::IDL_DUPLICATE_FIELD);
    EXPECT_EQ(
        parse_error("message A { optional int32 a = 1; } message A { optional int32 b = 2; }"),
        ErrorCode::IDL_DUPLICATE_SYMBOL);
    EXPECT_EQ(parse_error("message A { optional int32 a = 0; }"),
              ErrorCode::IDL_INVALID_FIELD_NUMBER);
    EXPECT_EQ(parse_error("message A { optional int32 a = 536870912; }"),
              ErrorCode::IDL_INVALID_FIELD_NUMBER);
    EXPECT_EQ(parse_error("message A { optional int32 a = 1 [packed = true]; }"),
              ErrorCode::IDL_SYNTAX_ERROR);
}

TEST(IdlParserTest, RejectsOversizedSource) {
    const std::string source(tinyrpc::IDL_MAX_SOURCE_SIZE + 1, ' ');
    EXPECT_EQ(parse_error(source), ErrorCode::LIMIT_EXCEEDED);
}

TEST(IdlParserTest, ClearsSchemaOnFailure) {
    Schema schema;
    ASSERT_TRUE(parse_idl("message A { optional int32 a = 1; }", schema).has_value());
    ASSERT_EQ(schema.message_count(), 1U);

    EXPECT_FALSE(parse_idl("message B { optional int32 b = ; }", schema).has_value());
    EXPECT_EQ(schema.message_count(), 0U);
    EXPECT_EQ(schema.find_message("A"), nullptr);
}

}  // namespace
