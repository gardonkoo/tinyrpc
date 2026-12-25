#include "tinyrpc/error_code.hpp"
#include "tinyrpc/idl/internal/generator.hpp"
#include "tinyrpc/idl/parser.hpp"
#include "tinyrpc/idl/schema.hpp"

#include <gtest/gtest.h>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::idl::parse_idl;
using tinyrpc::idl::Schema;
using ::tinyrpc::idl::internal::generate_header;
using ::tinyrpc::idl::internal::generate_service_header;
using ::tinyrpc::idl::internal::GeneratorOptions;
using ::tinyrpc::idl::internal::ServiceRole;

constexpr std::string_view SOURCE = R"IDL(
package demo.sample;

enum Color {
    RED = 1;
    BLUE = 2;
}

message Point {
    required int32 x = 1;
    optional int32 y = 2;
}

message Shape {
    required string name = 1;
    repeated Point points = 2;
    optional Color color = 3;
    repeated string labels = 4;
}
)IDL";

::tinyrpc::idl::internal::GeneratorOptions make_options() {
    ::tinyrpc::idl::internal::GeneratorOptions options;
    options.namespace_name = "demo::sample";
    options.header_guard = "TINYRPC_GENERATED_SAMPLE_HPP_";
    options.source_name = "sample.idl";
    return options;
}

TEST(IdlGeneratorTest, EmitsTypedDeclarations) {
    Schema schema;
    ASSERT_TRUE(parse_idl(SOURCE, schema).has_value());

    const auto generated = ::tinyrpc::idl::internal::generate_header(schema, make_options());
    ASSERT_TRUE(generated.has_value()) << std::string(tinyrpc::to_string(generated.error()));
    const std::string& header = generated.value();

    EXPECT_NE(header.find("#ifndef TINYRPC_GENERATED_SAMPLE_HPP_"), std::string::npos);
    EXPECT_NE(header.find("namespace demo::sample {"), std::string::npos);
    EXPECT_NE(header.find("enum class Color : std::int32_t {"), std::string::npos);
    EXPECT_NE(header.find("RED = 1,"), std::string::npos);
    EXPECT_NE(header.find("struct Point {"), std::string::npos);
    EXPECT_NE(header.find("std::int32_t x;  // 1"), std::string::npos);
    EXPECT_NE(header.find("std::optional<std::int32_t> y;  // 2"), std::string::npos);
    EXPECT_NE(header.find("std::vector<Point> points;  // 2"), std::string::npos);
    EXPECT_NE(header.find("std::optional<Color> color;  // 3"), std::string::npos);
    EXPECT_NE(header.find("static constexpr const char* kIdlName = \"Shape\";"), std::string::npos);
    EXPECT_NE(header.find("inline tinyrpc::Expected<void> decode(tinyrpc::BufferView input,"),
              std::string::npos);
    EXPECT_NE(header.find("static_cast<Color>((*field).as_int64())"), std::string::npos);
}

TEST(IdlGeneratorTest, EmitsAViewMemberForABorrowedField) {
    Schema schema;
    ASSERT_TRUE(parse_idl(R"IDL(
syntax = "proto2";
message M {
    required string text = 1;
    optional string note = 2 [borrowed = true];
}
)IDL",
                          schema)
                    .has_value());

    const auto generated = ::tinyrpc::idl::internal::generate_header(schema, make_options());
    ASSERT_TRUE(generated.has_value()) << std::string(tinyrpc::to_string(generated.error()));
    const std::string& header = generated.value();

    EXPECT_NE(header.find("std::string text;  // 1"), std::string::npos);
    EXPECT_NE(header.find("std::optional<std::string_view> note;  // 2"), std::string::npos);
    // The struct and the message have to meet through the borrowed setter and reader, not
    // through the owning ones.
    EXPECT_NE(header.find("set_borrowed_string("), std::string::npos);
    EXPECT_NE(header.find(".as_string_view()"), std::string::npos);
}

TEST(IdlGeneratorTest, OrdersNestedMessagesBeforeContainers) {
    Schema schema;
    ASSERT_TRUE(parse_idl(SOURCE, schema).has_value());

    const auto generated = ::tinyrpc::idl::internal::generate_header(schema, make_options());
    ASSERT_TRUE(generated.has_value());

    const std::size_t point = generated.value().find("struct Point {");
    const std::size_t shape = generated.value().find("struct Shape {");
    ASSERT_NE(point, std::string::npos);
    ASSERT_NE(shape, std::string::npos);
    EXPECT_LT(point, shape);
}

TEST(IdlGeneratorTest, RejectsCyclicMessages) {
    Schema schema;
    ASSERT_TRUE(parse_idl("message A { optional B b = 1; } message B { optional A a = 1; }", schema)
                    .has_value());

    const auto generated = ::tinyrpc::idl::internal::generate_header(schema, make_options());
    ASSERT_FALSE(generated.has_value());
    EXPECT_EQ(generated.error(), ErrorCode::IDL_CYCLIC_MESSAGE);
}

TEST(IdlGeneratorTest, RequiresHeaderGuard) {
    Schema schema;
    ASSERT_TRUE(parse_idl(SOURCE, schema).has_value());

    ::tinyrpc::idl::internal::GeneratorOptions options = make_options();
    options.header_guard.clear();
    const auto generated = ::tinyrpc::idl::internal::generate_header(schema, options);
    ASSERT_FALSE(generated.has_value());
    EXPECT_EQ(generated.error(), ErrorCode::IDL_SYNTAX_ERROR);
}

constexpr std::string_view SERVICE_SOURCE = R"IDL(
message Ping {
    required string text = 1;
}

message Pong {
    required string text = 1;
}

service PingService {
    rpc Ping(Ping) returns (Pong);
}
)IDL";

::tinyrpc::idl::internal::GeneratorOptions make_service_options() {
    ::tinyrpc::idl::internal::GeneratorOptions options;
    options.namespace_name = "demo::svc";
    options.header_guard = "TINYRPC_GENERATED_SVC_CLIENT_HPP_";
    options.source_name = "svc.idl";
    options.include_name = "svc.idl.hpp";
    return options;
}

TEST(IdlGeneratorTest, EmitsClientServiceHeader) {
    Schema schema;
    ASSERT_TRUE(parse_idl(SERVICE_SOURCE, schema).has_value());

    const auto generated = ::tinyrpc::idl::internal::generate_service_header(
        schema, make_service_options(), ::tinyrpc::idl::internal::ServiceRole::Client);
    ASSERT_TRUE(generated.has_value());
    const std::string& header = generated.value();

    EXPECT_NE(header.find("#include \"svc.idl.hpp\""), std::string::npos);
    EXPECT_NE(header.find("class PingServiceClient {"), std::string::npos);
    EXPECT_NE(header.find("using Call = std::function<tinyrpc::Expected<tinyrpc::Buffer>("),
              std::string::npos);
    EXPECT_NE(header.find("tinyrpc::Expected<Pong> Ping(const Ping& request) const {"),
              std::string::npos);
    EXPECT_NE(header.find("call_(service_name(), \"Ping\", payload.view())"), std::string::npos);
    EXPECT_EQ(header.find("class PingServiceDispatcher"), std::string::npos);
}

TEST(IdlGeneratorTest, EmitsServerServiceHeader) {
    Schema schema;
    ASSERT_TRUE(parse_idl(SERVICE_SOURCE, schema).has_value());

    const auto generated = ::tinyrpc::idl::internal::generate_service_header(
        schema, make_service_options(), ::tinyrpc::idl::internal::ServiceRole::Server);
    ASSERT_TRUE(generated.has_value());
    const std::string& header = generated.value();

    EXPECT_NE(header.find("class PingService {"), std::string::npos);
    EXPECT_NE(header.find("virtual tinyrpc::Expected<Pong> Ping(const Ping& request) = 0;"),
              std::string::npos);
    EXPECT_NE(header.find("class PingServiceDispatcher {"), std::string::npos);
    EXPECT_NE(header.find("if (method == \"Ping\")"), std::string::npos);
    EXPECT_NE(header.find("tinyrpc::ErrorCode::METHOD_NOT_FOUND"), std::string::npos);
    EXPECT_EQ(header.find("class PingServiceClient"), std::string::npos);
}

// The in-place half: the same methods, encoded into a buffer the caller owns, and a
// registration that hands that form to the server.
TEST(IdlGeneratorTest, EmitsTheInPlaceDispatcherAndRegistration) {
    Schema schema;
    ASSERT_TRUE(parse_idl(SERVICE_SOURCE, schema).has_value());

    const auto generated = ::tinyrpc::idl::internal::generate_service_header(
        schema, make_service_options(), ::tinyrpc::idl::internal::ServiceRole::Server);
    ASSERT_TRUE(generated.has_value());
    const std::string& header = generated.value();

    EXPECT_NE(header.find("tinyrpc::Expected<void> dispatch_into("), std::string::npos);
    EXPECT_NE(header.find("tinyrpc::BufferView request, tinyrpc::Buffer& out) const {"),
              std::string::npos);
    EXPECT_NE(header.find("return encode(*result, schema_, out);"), std::string::npos);
    EXPECT_NE(header.find("register_in_place_with(Server& server) const {"), std::string::npos);
    EXPECT_NE(header.find("server.register_in_place_service("), std::string::npos);
    // The original entry points stay, so a Server that only knows register_service keeps
    // compiling against the same header.
    EXPECT_NE(header.find("register_with(Server& server) const {"), std::string::npos);
}

TEST(IdlGeneratorTest, ServiceHeaderRequiresIncludeName) {
    Schema schema;
    ASSERT_TRUE(parse_idl(SERVICE_SOURCE, schema).has_value());

    ::tinyrpc::idl::internal::GeneratorOptions options = make_service_options();
    options.include_name.clear();
    const auto generated = ::tinyrpc::idl::internal::generate_service_header(
        schema, options, ::tinyrpc::idl::internal::ServiceRole::Client);
    ASSERT_FALSE(generated.has_value());
    EXPECT_EQ(generated.error(), ErrorCode::IDL_SYNTAX_ERROR);
}

}  // namespace

// ---- merged from tests/idl_generator_helpers_test.cpp ----
// Exercises the type-mapping helpers behind the C++ header generator directly,
// so every FieldType switch arm is checked without building a whole schema.

namespace tinyrpc::idl::idl_generator_helpers_test {

TEST(IdlGeneratorHelperTest, MapsEveryScalarFieldTypeToACppType) {
    EXPECT_STREQ(internal::detail::cpp_scalar_type(FieldType::BOOL), "bool");
    EXPECT_STREQ(internal::detail::cpp_scalar_type(FieldType::INT32), "std::int32_t");
    EXPECT_STREQ(internal::detail::cpp_scalar_type(FieldType::SINT32), "std::int32_t");
    EXPECT_STREQ(internal::detail::cpp_scalar_type(FieldType::SFIXED32), "std::int32_t");
    EXPECT_STREQ(internal::detail::cpp_scalar_type(FieldType::INT64), "std::int64_t");
    EXPECT_STREQ(internal::detail::cpp_scalar_type(FieldType::SINT64), "std::int64_t");
    EXPECT_STREQ(internal::detail::cpp_scalar_type(FieldType::SFIXED64), "std::int64_t");
    EXPECT_STREQ(internal::detail::cpp_scalar_type(FieldType::UINT32), "std::uint32_t");
    EXPECT_STREQ(internal::detail::cpp_scalar_type(FieldType::FIXED32), "std::uint32_t");
    EXPECT_STREQ(internal::detail::cpp_scalar_type(FieldType::UINT64), "std::uint64_t");
    EXPECT_STREQ(internal::detail::cpp_scalar_type(FieldType::FIXED64), "std::uint64_t");
    EXPECT_STREQ(internal::detail::cpp_scalar_type(FieldType::FLOAT), "float");
    EXPECT_STREQ(internal::detail::cpp_scalar_type(FieldType::DOUBLE), "double");
    EXPECT_STREQ(internal::detail::cpp_scalar_type(FieldType::STRING), "std::string");
    EXPECT_STREQ(internal::detail::cpp_scalar_type(FieldType::BYTES), "std::string");
    // Non-scalar types have no scalar spelling; the caller picks another path.
    EXPECT_STREQ(internal::detail::cpp_scalar_type(FieldType::ENUM), "void");
    EXPECT_STREQ(internal::detail::cpp_scalar_type(FieldType::MESSAGE), "void");
    EXPECT_STREQ(internal::detail::cpp_scalar_type(FieldType::MAP), "void");
}

TEST(IdlGeneratorHelperTest, NamesInnerTypesWithAndWithoutDescriptors) {
    const EnumDescriptor colour{"Colour", nullptr, 0};
    const MessageDescriptor nested{"Nested", nullptr, 0};

    EXPECT_EQ(internal::detail::cpp_inner_type(FieldType::ENUM, &colour, nullptr), "Colour");
    EXPECT_EQ(internal::detail::cpp_inner_type(FieldType::ENUM, nullptr, nullptr), "std::int32_t");
    EXPECT_EQ(internal::detail::cpp_inner_type(FieldType::MESSAGE, nullptr, &nested), "Nested");
    EXPECT_EQ(internal::detail::cpp_inner_type(FieldType::MESSAGE, nullptr, nullptr), "void");
    EXPECT_EQ(internal::detail::cpp_inner_type(FieldType::UINT32, nullptr, nullptr),
              "std::uint32_t");
}

TEST(IdlGeneratorHelperTest, WrapsTheInnerTypeAccordingToTheLabel) {
    FieldDescriptor field{"count", 1, FieldType::UINT32};
    EXPECT_EQ(internal::detail::cpp_value_type(field), "std::optional<std::uint32_t>");

    field.label = FieldLabel::REQUIRED;
    EXPECT_EQ(internal::detail::cpp_value_type(field), "std::uint32_t");

    field.label = FieldLabel::REPEATED;
    EXPECT_EQ(internal::detail::cpp_value_type(field), "std::vector<std::uint32_t>");
}

TEST(IdlGeneratorHelperTest, BuildsTheMapTypeFromTheEntryDescriptor) {
    const FieldDescriptor entry_fields[] = {{"key", 1, FieldType::STRING},
                                            {"value", 2, FieldType::UINT32}};
    const MessageDescriptor entry{"LabelsEntry", entry_fields, 2};

    FieldDescriptor map_field{"labels", 3, FieldType::MAP};
    map_field.message_type = &entry;
    map_field.key_type = FieldType::STRING;
    EXPECT_EQ(internal::detail::cpp_value_type(map_field), "std::map<std::string, std::uint32_t>");

    // An entry without a value field falls back to the 32-bit default.
    const FieldDescriptor key_only[] = {{"key", 1, FieldType::INT32}};
    const MessageDescriptor partial{"PartialEntry", key_only, 1};
    map_field.message_type = &partial;
    map_field.key_type = FieldType::INT64;
    EXPECT_EQ(internal::detail::cpp_value_type(map_field), "std::map<std::int64_t, std::int32_t>");

    // A map field with no entry descriptor at all keeps the defaults.
    FieldDescriptor bare{"bare", 4, FieldType::MAP};
    EXPECT_EQ(internal::detail::cpp_value_type(bare), "std::map<std::int32_t, std::int32_t>");
}

TEST(IdlGeneratorHelperTest, ChoosesTheSetterPerFieldType) {
    EXPECT_STREQ(internal::detail::field_setter(FieldType::BOOL), "set_bool");
    EXPECT_STREQ(internal::detail::field_setter(FieldType::INT32), "set_int64");
    EXPECT_STREQ(internal::detail::field_setter(FieldType::INT64), "set_int64");
    EXPECT_STREQ(internal::detail::field_setter(FieldType::SINT32), "set_int64");
    EXPECT_STREQ(internal::detail::field_setter(FieldType::SINT64), "set_int64");
    EXPECT_STREQ(internal::detail::field_setter(FieldType::SFIXED32), "set_int64");
    EXPECT_STREQ(internal::detail::field_setter(FieldType::SFIXED64), "set_int64");
    EXPECT_STREQ(internal::detail::field_setter(FieldType::ENUM), "set_int64");
    EXPECT_STREQ(internal::detail::field_setter(FieldType::UINT32), "set_uint64");
    EXPECT_STREQ(internal::detail::field_setter(FieldType::UINT64), "set_uint64");
    EXPECT_STREQ(internal::detail::field_setter(FieldType::FIXED32), "set_uint64");
    EXPECT_STREQ(internal::detail::field_setter(FieldType::FIXED64), "set_uint64");
    EXPECT_STREQ(internal::detail::field_setter(FieldType::FLOAT), "set_double");
    EXPECT_STREQ(internal::detail::field_setter(FieldType::DOUBLE), "set_double");
    EXPECT_STREQ(internal::detail::field_setter(FieldType::STRING), "set_string");
    EXPECT_STREQ(internal::detail::field_setter(FieldType::BYTES), "set_bytes");
    // Message and map fields are assigned, so they never reach a scalar setter.
    EXPECT_STREQ(internal::detail::field_setter(FieldType::MESSAGE), "set_int64");
    EXPECT_STREQ(internal::detail::field_setter(FieldType::MAP), "set_int64");
}

TEST(IdlGeneratorHelperTest, CastsTheSetterArgumentPerFieldType) {
    EXPECT_EQ(internal::detail::setter_argument(FieldType::BOOL, "value.count"), "value.count");
    EXPECT_EQ(internal::detail::setter_argument(FieldType::STRING, "value.name"), "value.name");
    EXPECT_EQ(internal::detail::setter_argument(FieldType::BYTES, "value.blob"), "value.blob");
    EXPECT_EQ(internal::detail::setter_argument(FieldType::INT32, "v"),
              "static_cast<std::int64_t>(v)");
    EXPECT_EQ(internal::detail::setter_argument(FieldType::INT64, "v"),
              "static_cast<std::int64_t>(v)");
    EXPECT_EQ(internal::detail::setter_argument(FieldType::SINT32, "v"),
              "static_cast<std::int64_t>(v)");
    EXPECT_EQ(internal::detail::setter_argument(FieldType::SINT64, "v"),
              "static_cast<std::int64_t>(v)");
    EXPECT_EQ(internal::detail::setter_argument(FieldType::SFIXED32, "v"),
              "static_cast<std::int64_t>(v)");
    EXPECT_EQ(internal::detail::setter_argument(FieldType::SFIXED64, "v"),
              "static_cast<std::int64_t>(v)");
    EXPECT_EQ(internal::detail::setter_argument(FieldType::ENUM, "v"),
              "static_cast<std::int64_t>(v)");
    EXPECT_EQ(internal::detail::setter_argument(FieldType::UINT32, "v"),
              "static_cast<std::uint64_t>(v)");
    EXPECT_EQ(internal::detail::setter_argument(FieldType::UINT64, "v"),
              "static_cast<std::uint64_t>(v)");
    EXPECT_EQ(internal::detail::setter_argument(FieldType::FIXED32, "v"),
              "static_cast<std::uint64_t>(v)");
    EXPECT_EQ(internal::detail::setter_argument(FieldType::FIXED64, "v"),
              "static_cast<std::uint64_t>(v)");
    EXPECT_EQ(internal::detail::setter_argument(FieldType::FLOAT, "v"), "static_cast<double>(v)");
    EXPECT_EQ(internal::detail::setter_argument(FieldType::DOUBLE, "v"), "static_cast<double>(v)");
    EXPECT_EQ(internal::detail::setter_argument(FieldType::MESSAGE, "v"), "v");
    EXPECT_EQ(internal::detail::setter_argument(FieldType::MAP, "v"), "v");
}

TEST(IdlGeneratorHelperTest, ReadsEveryScalarFieldType) {
    EXPECT_EQ(internal::detail::reader_expression(FieldType::BOOL, "v"), "v.as_bool()");
    EXPECT_EQ(internal::detail::reader_expression(FieldType::INT32, "v"),
              "static_cast<std::int32_t>(v.as_int64())");
    EXPECT_EQ(internal::detail::reader_expression(FieldType::INT64, "v"), "v.as_int64()");
    EXPECT_EQ(internal::detail::reader_expression(FieldType::SINT32, "v"),
              "static_cast<std::int32_t>(v.as_int64())");
    EXPECT_EQ(internal::detail::reader_expression(FieldType::SINT64, "v"), "v.as_int64()");
    EXPECT_EQ(internal::detail::reader_expression(FieldType::SFIXED32, "v"),
              "static_cast<std::int32_t>(v.as_int64())");
    EXPECT_EQ(internal::detail::reader_expression(FieldType::SFIXED64, "v"), "v.as_int64()");
    EXPECT_EQ(internal::detail::reader_expression(FieldType::UINT32, "v"),
              "static_cast<std::uint32_t>(v.as_uint64())");
    EXPECT_EQ(internal::detail::reader_expression(FieldType::FIXED32, "v"),
              "static_cast<std::uint32_t>(v.as_uint64())");
    EXPECT_EQ(internal::detail::reader_expression(FieldType::UINT64, "v"), "v.as_uint64()");
    EXPECT_EQ(internal::detail::reader_expression(FieldType::FIXED64, "v"), "v.as_uint64()");
    EXPECT_EQ(internal::detail::reader_expression(FieldType::FLOAT, "v"),
              "static_cast<float>(v.as_double())");
    EXPECT_EQ(internal::detail::reader_expression(FieldType::DOUBLE, "v"), "v.as_double()");
    EXPECT_EQ(internal::detail::reader_expression(FieldType::STRING, "v"), "v.as_string()");
    EXPECT_EQ(internal::detail::reader_expression(FieldType::BYTES, "v"), "v.as_string()");
    EXPECT_EQ(internal::detail::reader_expression(FieldType::ENUM, "v"), "v.as_int64()");
    EXPECT_EQ(internal::detail::reader_expression(FieldType::MESSAGE, "v"), "v.as_int64()");
    EXPECT_EQ(internal::detail::reader_expression(FieldType::MAP, "v"), "v.as_int64()");
}

TEST(IdlGeneratorHelperTest, CastsEnumReadersThroughTheEnumName) {
    const EnumDescriptor colour{"Colour", nullptr, 0};
    FieldDescriptor field{"shade", 1, FieldType::ENUM};
    field.enum_type = &colour;
    EXPECT_EQ(internal::detail::typed_reader(field, "v"), "static_cast<Colour>(v.as_int64())");

    field.enum_type = nullptr;
    EXPECT_EQ(internal::detail::typed_reader(field, "v"),
              "static_cast<std::int32_t>(v.as_int64())");

    FieldDescriptor scalar{"count", 2, FieldType::UINT32};
    EXPECT_EQ(internal::detail::typed_reader(scalar, "v"),
              "static_cast<std::uint32_t>(v.as_uint64())");
}

TEST(IdlGeneratorHelperTest, ListsTheOtherMembersOfTheOneofGroup) {
    const std::uint32_t members[] = {1, 2, 3};
    const OneofDescriptor group{"choice", members, 3};
    const MessageDescriptor message{"Holder", nullptr, 0, &group, 1};

    FieldDescriptor field{"middle", 2, FieldType::INT32};
    field.oneof_name = "choice";
    const std::vector<std::uint32_t> siblings = internal::detail::oneof_siblings(message, field);
    ASSERT_EQ(siblings.size(), 2U);
    EXPECT_EQ(siblings[0], 1U);
    EXPECT_EQ(siblings[1], 3U);

    // A field outside any oneof has no siblings.
    FieldDescriptor plain{"plain", 4, FieldType::INT32};
    EXPECT_TRUE(internal::detail::oneof_siblings(message, plain).empty());

    // A oneof name that the message does not declare is treated the same way.
    field.oneof_name = "missing";
    EXPECT_TRUE(internal::detail::oneof_siblings(message, field).empty());
}

TEST(IdlGeneratorHelperTest, EmitsTheEmptyMessageShapes) {
    const MessageDescriptor empty{"Empty", nullptr, 0};

    std::string header;
    internal::detail::emit_struct(header, empty);
    EXPECT_NE(header.find("// No fields."), std::string::npos);

    std::string conversion;
    internal::detail::emit_to_message(conversion, empty);
    EXPECT_NE(conversion.find("(void)value;"), std::string::npos);
}

}  // namespace tinyrpc::idl::idl_generator_helpers_test
