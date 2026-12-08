#include "tinyrpc/idl/generator.hpp"

#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/idl/parser.hpp"
#include "tinyrpc/idl/schema.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::idl::generate_header;
using tinyrpc::idl::GeneratorOptions;
using tinyrpc::idl::parse_idl;
using tinyrpc::idl::Schema;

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

}  // namespace
