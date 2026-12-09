#include "tinyrpc/idl/generator.hpp"

#include <cstddef>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/idl/parser.hpp"
#include "tinyrpc/idl/schema.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::idl::generate_header;
using tinyrpc::idl::generate_service_header;
using tinyrpc::idl::GeneratorOptions;
using tinyrpc::idl::parse_idl;
using tinyrpc::idl::Schema;
using tinyrpc::idl::ServiceRole;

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

GeneratorOptions make_options() {
    GeneratorOptions options;
    options.namespace_name = "demo::sample";
    options.header_guard = "TINYRPC_GENERATED_SAMPLE_HPP_";
    options.source_name = "sample.idl";
    return options;
}

TEST(IdlGeneratorTest, EmitsTypedDeclarations) {
    Schema schema;
    ASSERT_TRUE(parse_idl(SOURCE, schema).has_value());

    const auto generated = generate_header(schema, make_options());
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

TEST(IdlGeneratorTest, OrdersNestedMessagesBeforeContainers) {
    Schema schema;
    ASSERT_TRUE(parse_idl(SOURCE, schema).has_value());

    const auto generated = generate_header(schema, make_options());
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

    const auto generated = generate_header(schema, make_options());
    ASSERT_FALSE(generated.has_value());
    EXPECT_EQ(generated.error(), ErrorCode::IDL_CYCLIC_MESSAGE);
}

TEST(IdlGeneratorTest, RequiresHeaderGuard) {
    Schema schema;
    ASSERT_TRUE(parse_idl(SOURCE, schema).has_value());

    GeneratorOptions options = make_options();
    options.header_guard.clear();
    const auto generated = generate_header(schema, options);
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

GeneratorOptions make_service_options() {
    GeneratorOptions options;
    options.namespace_name = "demo::svc";
    options.header_guard = "TINYRPC_GENERATED_SVC_CLIENT_HPP_";
    options.source_name = "svc.idl";
    options.include_name = "svc.idl.hpp";
    return options;
}

TEST(IdlGeneratorTest, EmitsClientServiceHeader) {
    Schema schema;
    ASSERT_TRUE(parse_idl(SERVICE_SOURCE, schema).has_value());

    const auto generated =
        generate_service_header(schema, make_service_options(), ServiceRole::Client);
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

    const auto generated =
        generate_service_header(schema, make_service_options(), ServiceRole::Server);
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

TEST(IdlGeneratorTest, ServiceHeaderRequiresIncludeName) {
    Schema schema;
    ASSERT_TRUE(parse_idl(SERVICE_SOURCE, schema).has_value());

    GeneratorOptions options = make_service_options();
    options.include_name.clear();
    const auto generated = generate_service_header(schema, options, ServiceRole::Client);
    ASSERT_FALSE(generated.has_value());
    EXPECT_EQ(generated.error(), ErrorCode::IDL_SYNTAX_ERROR);
}

}  // namespace
