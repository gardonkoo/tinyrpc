#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/idl/binary_codec.hpp"
#include "tinyrpc/idl/descriptor.hpp"
#include "tinyrpc/idl/dynamic_message.hpp"
#include "tinyrpc/idl/field_type.hpp"
#include "tinyrpc/idl/parser.hpp"
#include "tinyrpc/idl/schema.hpp"
#include "tinyrpc/util/buffer.hpp"

#include <gtest/gtest.h>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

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

// ---- merged from tests/idl_parser_edge_test.cpp ----

namespace idl_parser_edge_test {

using tinyrpc::ErrorCode;
using tinyrpc::idl::parse_idl;
using tinyrpc::idl::Schema;

struct Rejection {
    std::string_view source;
    ErrorCode expected;
};

TEST(IdlParserEdgeTest, ReportsTheFirstProblem) {
    const Rejection rejections[] = {
        // Lexer.
        {"#", ErrorCode::IDL_SYNTAX_ERROR},
        {"/* unterminated", ErrorCode::IDL_SYNTAX_ERROR},
        {"message M { optional int32 a = 99999999999999999999; }", ErrorCode::VALUE_OVERFLOW},
        // Top level.
        {"foo bar", ErrorCode::IDL_SYNTAX_ERROR},
        {"package a; package b;", ErrorCode::IDL_DUPLICATE_SYMBOL},
        {"package a#;", ErrorCode::IDL_SYNTAX_ERROR},
        {"package .a;", ErrorCode::IDL_SYNTAX_ERROR},
        {"package a.;", ErrorCode::IDL_SYNTAX_ERROR},
        // Message shape.
        {"message", ErrorCode::IDL_SYNTAX_ERROR},
        {"message M { optional int32 1 = 1; }", ErrorCode::IDL_SYNTAX_ERROR},
        {"message M { optional int32 a 1; }", ErrorCode::IDL_SYNTAX_ERROR},
        {"message M { optional int32 a = 1 }", ErrorCode::IDL_SYNTAX_ERROR},
        {"message M { optional int32 a = 1#; }", ErrorCode::IDL_SYNTAX_ERROR},
        {"message M { optional int32 a = 1; ", ErrorCode::IDL_SYNTAX_ERROR},
        {"message M { optional int32 a = 0; }", ErrorCode::IDL_INVALID_FIELD_NUMBER},
        {"message M { optional int32 a = 999999999; }", ErrorCode::IDL_INVALID_FIELD_NUMBER},
        {"message M { optional Missing a = 1; }", ErrorCode::IDL_UNKNOWN_TYPE},
        // Field options.
        {"message M { repeated int32 a = 1 [packed = maybe]; }", ErrorCode::IDL_SYNTAX_ERROR},
        {"message M { repeated int32 a = 1 [packed true]; }", ErrorCode::IDL_SYNTAX_ERROR},
        {"message M { optional int32 a = 1 [packed = true]; }", ErrorCode::IDL_SYNTAX_ERROR},
        {"message M { optional int32 a = 1 [borrowed = true]; }", ErrorCode::IDL_SYNTAX_ERROR},
        {"message M { repeated string a = 1 [borrowed = true]; }", ErrorCode::IDL_SYNTAX_ERROR},
        {"message M { optional string a = 1 [borrowed = maybe]; }", ErrorCode::IDL_SYNTAX_ERROR},
        {"message M { optional string a = 1 [borrowed = true, default = \"x\"]; }",
         ErrorCode::IDL_SYNTAX_ERROR},
        {"message M { optional int32 a = 1 [default = ]; }", ErrorCode::IDL_SYNTAX_ERROR},
        {"message M { option foo; }", ErrorCode::IDL_SYNTAX_ERROR},
        {"option foo = 1", ErrorCode::IDL_SYNTAX_ERROR},
        // Maps.
        {"message M { map<string int32> m = 1; }", ErrorCode::IDL_SYNTAX_ERROR},
        {"message M { map<string, int32 m = 1; }", ErrorCode::IDL_SYNTAX_ERROR},
        {"message M { map<string, int32> m = 0; }", ErrorCode::IDL_INVALID_FIELD_NUMBER},
        {"message M { map<float, int32> m = 1; }", ErrorCode::IDL_INVALID_MAP_KEY_TYPE},
        {"message M { map<string, Missing> m = 1; }", ErrorCode::IDL_UNKNOWN_TYPE},
        // Oneof.
        {"message M { oneof c { int32 a = 0; } }", ErrorCode::IDL_INVALID_FIELD_NUMBER},
        {"message M { oneof c { optional int32 a = 1; } }", ErrorCode::IDL_SYNTAX_ERROR},
        {"message M { oneof c { int32 a 1; } }", ErrorCode::IDL_SYNTAX_ERROR},
        // Duplicate members inside one message.
        {"message M { optional int32 a = 1; optional int32 b = 1; }",
         ErrorCode::IDL_DUPLICATE_FIELD},
        {"message M { optional int32 a = 1; optional int64 a = 2; }",
         ErrorCode::IDL_DUPLICATE_FIELD},
        // Duplicate symbols.
        {"message M { } message M { }", ErrorCode::IDL_DUPLICATE_SYMBOL},
        {"message A { } enum A { X = 0; }", ErrorCode::IDL_DUPLICATE_SYMBOL},
        {"message A { } service A { }", ErrorCode::IDL_DUPLICATE_SYMBOL},
        {"enum E { A = 0; } enum E { B = 0; }", ErrorCode::IDL_DUPLICATE_SYMBOL},
        {"enum E { A = 0; A = 1; }", ErrorCode::IDL_DUPLICATE_SYMBOL},
        // Enums.
        {"enum E { A = 2147483648; }", ErrorCode::IDL_INVALID_FIELD_NUMBER},
        {"enum E { A = -; }", ErrorCode::IDL_SYNTAX_ERROR},
        {"enum E { A 0; }", ErrorCode::IDL_SYNTAX_ERROR},
        {"enum E { 0 = 0; }", ErrorCode::IDL_SYNTAX_ERROR},
        {"enum E { A = 0 }", ErrorCode::IDL_SYNTAX_ERROR},
        // Services.
        {"service S { foo; }", ErrorCode::IDL_SYNTAX_ERROR},
        {"service S { rpc (A) returns (B); }", ErrorCode::IDL_SYNTAX_ERROR},
        {"service S { rpc F A) returns (B); }", ErrorCode::IDL_SYNTAX_ERROR},
        {"service S { rpc F (A) (B); }", ErrorCode::IDL_SYNTAX_ERROR},
        {"service S { rpc F (A returns (B); }", ErrorCode::IDL_SYNTAX_ERROR},
        {"service S { rpc F (A) returns B); }", ErrorCode::IDL_SYNTAX_ERROR},
        {"service S { rpc F (A) returns (B) }", ErrorCode::IDL_SYNTAX_ERROR},
        {"message A { } message B { } service S { rpc F (A) returns (Missing); }",
         ErrorCode::IDL_UNKNOWN_TYPE},
        {"message A { } message B { } service S { rpc F (Missing) returns (B); }",
         ErrorCode::IDL_UNKNOWN_TYPE},
        {"message A { } message B { } service S { rpc F (A) returns (B); rpc F (A) returns (B); }",
         ErrorCode::IDL_DUPLICATE_SYMBOL},
    };

    for (const Rejection& rejection : rejections) {
        Schema schema;
        const auto result = parse_idl(rejection.source, schema);
        ASSERT_FALSE(result.has_value()) << rejection.source;
        EXPECT_EQ(result.error(), rejection.expected) << rejection.source;
    }
}

TEST(IdlParserEdgeTest, RejectsAnOversizedIdentifier) {
    const std::string source = "message M { optional int32 " + std::string(200, 'a') + " = 1; }";
    Schema schema;
    const auto result = parse_idl(source, schema);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(IdlParserEdgeTest, AcceptsTheShapesThatAreLegal) {
    Schema schema;
    const auto result = parse_idl(R"(
/* a block
   comment */
message M {
    repeated int32 a = 1 [packed = false, ];
    repeated int32 b = 2 [packed = true, packed = false];
    map<string, M> nested = 3;
}
enum E {
    NEGATIVE = -1;
    ZERO = 0;
}
message Call {
    optional M payload = 1;
}
service S {
    rpc Call (Call) returns (Call);
}
)",
                                  schema);
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(schema.message_count(), 2U);
    EXPECT_EQ(schema.enum_count(), 1U);
    EXPECT_EQ(schema.service_count(), 1U);
}

}  // namespace idl_parser_edge_test

// ---- merged from tests/idl_parser_lexer_test.cpp ----
// Lexer and grammar error paths of the IDL parser. Each case places a token the
// lexer cannot produce right after the construct under test, so the error has to
// travel back through that construct's own check instead of being reported by the
// top level dispatcher.

namespace idl_parser_lexer_test {

using tinyrpc::ErrorCode;
using tinyrpc::idl::parse_idl;
using tinyrpc::idl::Schema;

// An unterminated string literal: the lexer refuses it, so any advance() that
// reads this token fails and the surrounding check has to propagate the error.
constexpr std::string_view kPoison = "\"oops";

bool parses(std::string_view source) {
    Schema schema;
    return parse_idl(source, schema).has_value();
}

void expect_refused(const std::vector<std::string>& sources) {
    for (const std::string& source : sources) {
        EXPECT_FALSE(parses(source)) << source;
    }
}

TEST(IdlParserLexerEdgeTest, PropagatesFailuresWhileReadingNames) {
    expect_refused({
        "package " + std::string(kPoison),
        "package a." + std::string(kPoison),
        "package a.;",
        "package a",
        "package a; package b;",
        "message " + std::string(kPoison),
        "message M " + std::string(kPoison),
        "message M {",
        "message M { required " + std::string(kPoison),
        "message M { optional int32 a = 1; }" + std::string(kPoison),
        "message M { required int32 5 = 1; }",
        "message M { required int32 a 1; }",
        "message M { required int32 a = x; }",
        "message M { required int32 a = 1 x }",
    });
}

TEST(IdlParserLexerEdgeTest, PropagatesFailuresWhileReadingFieldOptions) {
    expect_refused({
        "message M { required int32 a = 1 [" + std::string(kPoison),
        "message M { required int32 a = 1 [1] }",
        "message M { required int32 a = 1 [packed = " + std::string(kPoison),
        "message M { required int32 a = 1 [packed = true, " + std::string(kPoison),
        "message M { required int32 a = 1 [packed = true] }",
    });
}

TEST(IdlParserLexerEdgeTest, PropagatesFailuresInsideAMapField) {
    expect_refused({
        "message M { map " + std::string(kPoison),
        "message M { map string, int32> m = 1; }",
        "message M { map<1, int32> m = 1; }",
        "message M { map<string int32> m = 1; }",
        "message M { map<string, > m = 1; }",
        "message M { map<string, int32 5 = 1; }",
        "message M { map<string, int32> 5 = 1; }",
        "message M { map<string, int32> m 1; }",
        "message M { map<string, int32> m = x; }",
        "message M { map<string, int32> m = 1 x }",
        "message M { map<string, int32> m = 1 }",
    });
}

TEST(IdlParserLexerEdgeTest, PropagatesFailuresInsideAOneof) {
    expect_refused({
        "message M { oneof " + std::string(kPoison),
        "message M { oneof 5 { } }",
        "message M { oneof c " + std::string(kPoison),
        "message M { oneof c { }" + std::string(kPoison),
        "message M { oneof c { 5 = 1; } }",
        "message M { oneof c { int32 = 1; } }",
        "message M { oneof c { int32 a 1; } }",
        "message M { oneof c { int32 a = x; } }",
        "message M { oneof c { int32 a = 1 x } }",
        "message M { oneof c { int32 a = 0; } }",
    });
}

TEST(IdlParserLexerEdgeTest, PropagatesFailuresInsideAnEnum) {
    expect_refused({
        "enum " + std::string(kPoison),
        "enum E 5 { }",
        "enum E { A = -" + std::string(kPoison),
        "enum E { A = 1 }",
        "enum E { A = 1; }" + std::string(kPoison),
        "enum E { 5 = 1; }",
        "enum E { A 1; }",
        "enum E { A = 1.5; }",
    });
}

TEST(IdlParserLexerEdgeTest, PropagatesFailuresInsideAService) {
    // The two message types exist, so a case that mentions X and Y fails for the
    // injected token rather than for an unresolved type.
    const std::string types = "message X {} message Y {} ";
    expect_refused({
        "service " + std::string(kPoison),
        "service S 5 { }",
        "service S { 5 }",
        "service S { rpc " + std::string(kPoison),
        types + "service S { rpc Echo " + std::string(kPoison),
        types + "service S { rpc Echo (" + std::string(kPoison),
        types + "service S { rpc Echo (X " + std::string(kPoison),
        types + "service S { rpc Echo (X) " + std::string(kPoison),
        types + "service S { rpc Echo (X) returns " + std::string(kPoison),
        types + "service S { rpc Echo (X) returns (" + std::string(kPoison),
        types + "service S { rpc Echo (X) returns (Y " + std::string(kPoison),
        types + "service S { rpc Echo (X) returns (Y) x }",
        types + "service S { rpc Echo (X) returns (Y); }" + std::string(kPoison),
    });
}

TEST(IdlParserLimitTest, RefusesOneMessageTooMany) {
    std::string source;
    for (std::size_t index = 0; index <= tinyrpc::IDL_MAX_MESSAGE_COUNT; ++index) {
        source += "message M";
        source += std::to_string(index);
        source += " {}\n";
    }
    Schema schema;
    const auto parsed = parse_idl(source, schema);
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(IdlParserLimitTest, RefusesOneFieldTooMany) {
    std::string source = "message M {\n";
    for (std::size_t index = 0; index <= tinyrpc::IDL_MAX_FIELD_COUNT_PER_MESSAGE; ++index) {
        source += "required int32 f";
        source += std::to_string(index + 1);
        source += " = ";
        source += std::to_string(index + 1);
        source += ";\n";
    }
    source += "}\n";
    Schema schema;
    const auto parsed = parse_idl(source, schema);
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(IdlParserLimitTest, RefusesOneOneofTooMany) {
    std::string source = "message M {\n";
    for (std::size_t index = 0; index <= tinyrpc::IDL_MAX_ONEOF_COUNT_PER_MESSAGE; ++index) {
        source += "oneof c";
        source += std::to_string(index);
        source += " { int32 a";
        source += std::to_string(index);
        source += " = ";
        source += std::to_string(index + 1);
        source += "; }\n";
    }
    source += "}\n";
    Schema schema;
    const auto parsed = parse_idl(source, schema);
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(IdlParserLimitTest, RefusesOneOneofMemberTooMany) {
    std::string source = "message M { oneof c {\n";
    for (std::size_t index = 0; index <= tinyrpc::IDL_MAX_ONEOF_MEMBER_COUNT; ++index) {
        source += "int32 a";
        source += std::to_string(index);
        source += " = ";
        source += std::to_string(index + 1);
        source += ";\n";
    }
    source += "} }\n";
    Schema schema;
    const auto parsed = parse_idl(source, schema);
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(IdlParserLimitTest, RefusesOneEnumTooMany) {
    std::string source;
    for (std::size_t index = 0; index <= tinyrpc::IDL_MAX_ENUM_COUNT; ++index) {
        source += "enum E";
        source += std::to_string(index);
        source += " { A = 0; }\n";
    }
    Schema schema;
    const auto parsed = parse_idl(source, schema);
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(IdlParserLimitTest, RefusesOneEnumValueTooMany) {
    std::string source = "enum E {\n";
    for (std::size_t index = 0; index <= tinyrpc::IDL_MAX_ENUM_VALUE_COUNT; ++index) {
        source += "V";
        source += std::to_string(index);
        source += " = ";
        source += std::to_string(index);
        source += ";\n";
    }
    source += "}\n";
    Schema schema;
    const auto parsed = parse_idl(source, schema);
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(IdlParserLimitTest, RefusesOneServiceTooMany) {
    std::string source = "message X {}\n";
    for (std::size_t index = 0; index <= tinyrpc::IDL_MAX_SERVICE_COUNT; ++index) {
        source += "service S";
        source += std::to_string(index);
        source += " { }\n";
    }
    Schema schema;
    const auto parsed = parse_idl(source, schema);
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(IdlParserLimitTest, RefusesOneMethodTooMany) {
    std::string source = "message X {}\nservice S {\n";
    for (std::size_t index = 0; index <= tinyrpc::IDL_MAX_METHOD_COUNT_PER_SERVICE; ++index) {
        source += "rpc M";
        source += std::to_string(index);
        source += " (X) returns (X);\n";
    }
    source += "}\n";
    Schema schema;
    const auto parsed = parse_idl(source, schema);
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(IdlParserLimitTest, RefusesADuplicateFieldNumber) {
    Schema schema;
    const auto parsed =
        parse_idl("message M { required int32 a = 1; optional int32 b = 1; }", schema);
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error(), ErrorCode::IDL_DUPLICATE_FIELD);
}

TEST(IdlParserLexerEdgeTest, AcceptsTheWellFormedShapes) {
    // The same constructs with legal tokens, so the cases above are known to fail
    // for the injected token and not for the shape of the source.
    EXPECT_TRUE(parses("package demo;"));
    EXPECT_TRUE(parses("message M { required int32 a = 1; optional string b = 2; }"));
    EXPECT_TRUE(parses("message M { required int32 a = 1 [packed = false]; }"));
    EXPECT_TRUE(parses("message V { required int32 a = 1; } message M { map<string, V> m = 1; }"));
    EXPECT_TRUE(parses("message M { oneof c { int32 a = 1; string b = 2; } }"));
    EXPECT_TRUE(parses("enum E { A = 0; B = -1; }"));
    EXPECT_TRUE(parses("message Q {}\nservice S { rpc M (Q) returns (Q); }"));
}

}  // namespace idl_parser_lexer_test

// ---- syntax, options and semantic validation ----

namespace idl_parser_syntax_options_test {

using tinyrpc::ErrorCode;
using tinyrpc::idl::EnumDescriptor;
using tinyrpc::idl::FieldDescriptor;
using tinyrpc::idl::IdlSyntax;
using tinyrpc::idl::MessageDescriptor;
using tinyrpc::idl::parse_idl;
using tinyrpc::idl::Schema;

ErrorCode parse_error(std::string_view source) {
    Schema schema;
    const auto result = parse_idl(source, schema);
    return result.has_value() ? ErrorCode::OK : result.error();
}

TEST(IdlParserSyntaxTest, DefaultsToProto2AndRecordsExplicitSyntax) {
    Schema schema;
    ASSERT_TRUE(parse_idl("message M { optional int32 a = 1; }", schema).has_value());
    EXPECT_EQ(schema.syntax(), IdlSyntax::PROTO2);

    ASSERT_TRUE(
        parse_idl("syntax = \"proto2\"; message M { optional int32 a = 1; }", schema).has_value());
    EXPECT_EQ(schema.syntax(), IdlSyntax::PROTO2);

    ASSERT_TRUE(
        parse_idl("syntax = \"proto3\"; message M { optional int32 a = 1; }", schema).has_value());
    EXPECT_EQ(schema.syntax(), IdlSyntax::PROTO3);
}

TEST(IdlParserSyntaxTest, RejectsMalformedOrMisplacedSyntax) {
    EXPECT_EQ(parse_error("syntax = \"proto4\";"), ErrorCode::IDL_SYNTAX_ERROR);
    EXPECT_EQ(parse_error("syntax = \"proto3\"; syntax = \"proto2\";"),
              ErrorCode::IDL_SYNTAX_ERROR);
    EXPECT_EQ(parse_error("message M { optional int32 a = 1; } syntax = \"proto3\";"),
              ErrorCode::IDL_SYNTAX_ERROR);
    EXPECT_EQ(parse_error("package demo; syntax = \"proto3\";"), ErrorCode::IDL_SYNTAX_ERROR);
    EXPECT_EQ(parse_error("syntax proto3;"), ErrorCode::IDL_SYNTAX_ERROR);
    EXPECT_EQ(parse_error("syntax = \"proto3\""), ErrorCode::IDL_SYNTAX_ERROR);
}

TEST(IdlParserOptionsTest, AcceptsOptionsAtEveryLevelAndRecordsTheOnesThatMatter) {
    Schema schema;
    const auto result = parse_idl(R"IDL(
syntax = "proto2";
option java_package = "demo.options";
option (custom.file_opt) = { name: "x" count: 2 };
message M {
    option deprecated = true;
    optional int32 a = 1 [default = -5, json_name = "aValue", deprecated = true];
    repeated int32 b = 2 [packed = true, deprecated = false];
    optional string c = 3 [default = "text"];
    repeated int32 d = 4 [packed = false, (pkg.ext) = { nested: { value: 1 } }];
    map<string, int32> e = 5 [deprecated = true];
}
enum E {
    option allow_alias = true;
    A = 0;
    B = 0;
}
service S {
    option deprecated = true;
    rpc Call (M) returns (M) {
        option deprecated = true;
        option (pkg.method_opt) = 1;
    }
}
)IDL",
                                  schema);
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());

    const MessageDescriptor* message = schema.find_message("M");
    ASSERT_NE(message, nullptr);
    const FieldDescriptor* a = message->find_field(1);
    ASSERT_NE(a, nullptr);
    EXPECT_TRUE(a->has_default);
    EXPECT_EQ(a->default_value, "-5");

    const FieldDescriptor* b = message->find_field(2);
    ASSERT_NE(b, nullptr);
    EXPECT_TRUE(b->packed);

    const FieldDescriptor* c = message->find_field(3);
    ASSERT_NE(c, nullptr);
    EXPECT_TRUE(c->has_default);
    EXPECT_EQ(c->default_value, "\"text\"");

    const FieldDescriptor* d = message->find_field(4);
    ASSERT_NE(d, nullptr);
    EXPECT_FALSE(d->packed);

    const EnumDescriptor* enumeration = schema.find_enum("E");
    ASSERT_NE(enumeration, nullptr);
    EXPECT_TRUE(enumeration->allow_alias);
    ASSERT_EQ(enumeration->value_count, 2U);
    EXPECT_EQ(enumeration->values[1].number, 0);
}

TEST(IdlParserOptionsTest, ReadsTheBorrowedOptionOnlyWhereItCanWork) {
    Schema schema;
    const auto result = parse_idl(R"IDL(
syntax = "proto2";
message M {
    required string owned = 1;
    optional string note = 2 [borrowed = true];
    optional bytes blob = 3 [borrowed = true];
    optional string plain = 4 [borrowed = false];
}
)IDL",
                                  schema);
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());

    const MessageDescriptor* message = schema.find_message("M");
    ASSERT_NE(message, nullptr);
    const FieldDescriptor* note = message->find_field(2);
    ASSERT_NE(note, nullptr);
    EXPECT_TRUE(note->borrowed);
    const FieldDescriptor* blob = message->find_field(3);
    ASSERT_NE(blob, nullptr);
    EXPECT_TRUE(blob->borrowed);
    const FieldDescriptor* owned = message->find_field(1);
    ASSERT_NE(owned, nullptr);
    EXPECT_FALSE(owned->borrowed);
    const FieldDescriptor* plain = message->find_field(4);
    ASSERT_NE(plain, nullptr);
    EXPECT_FALSE(plain->borrowed);

    // A proto3 string declares no default, so it can borrow as well.
    Schema proto3;
    ASSERT_TRUE(
        parse_idl("syntax = \"proto3\"; message N { string text = 1 [borrowed = true]; }", proto3)
            .has_value());
    const MessageDescriptor* other = proto3.find_message("N");
    ASSERT_NE(other, nullptr);
    EXPECT_TRUE(other->find_field(1)->borrowed);
}

TEST(IdlParserOptionsTest, RejectsDuplicateEnumNumbersWithoutAllowAlias) {
    EXPECT_EQ(parse_error("enum E { A = 0; B = 0; }"), ErrorCode::IDL_DUPLICATE_ENUM_VALUE);
    EXPECT_TRUE(parse_error("enum E { option allow_alias = true; A = 0; B = 0; }") ==
                ErrorCode::OK);
}

TEST(IdlParserSemanticTest, RejectsReservedProtobufFieldNumbers) {
    EXPECT_EQ(parse_error("message M { optional int32 a = 19000; }"),
              ErrorCode::IDL_INVALID_FIELD_NUMBER);
    EXPECT_EQ(parse_error("message M { optional int32 a = 19999; }"),
              ErrorCode::IDL_INVALID_FIELD_NUMBER);
    EXPECT_EQ(parse_error("message M { map<string, int32> a = 19000; }"),
              ErrorCode::IDL_INVALID_FIELD_NUMBER);
    EXPECT_EQ(parse_error("message M { oneof c { int32 a = 19500; } }"),
              ErrorCode::IDL_INVALID_FIELD_NUMBER);
    EXPECT_EQ(parse_error("message M { optional int32 a = 18999; optional int32 b = 20000; }"),
              ErrorCode::OK);
}

TEST(IdlParserSemanticTest, EnforcesProto3FirstEnumValueZero) {
    EXPECT_EQ(parse_error("syntax = \"proto3\"; enum E { A = 1; }"),
              ErrorCode::IDL_INVALID_ENUM_VALUE);
    EXPECT_EQ(parse_error("syntax = \"proto3\"; enum E { A = -1; }"),
              ErrorCode::IDL_INVALID_ENUM_VALUE);
    EXPECT_EQ(parse_error("syntax = \"proto3\"; enum E { A = 0; B = 1; }"), ErrorCode::OK);
    EXPECT_EQ(parse_error("syntax = \"proto2\"; enum E { A = 1; }"), ErrorCode::OK);
}

}  // namespace idl_parser_syntax_options_test
