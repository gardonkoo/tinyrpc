#include <gtest/gtest.h>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/idl/binary_codec.hpp"
#include "tinyrpc/idl/dynamic_message.hpp"
#include "tinyrpc/idl/generator.hpp"
#include "tinyrpc/idl/parser.hpp"
#include "tinyrpc/idl/schema.hpp"

namespace tinyrpc::idl {
namespace {

std::string bytes_of(const std::vector<std::uint8_t>& bytes) {
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

void put_tag(Buffer& output, std::uint32_t number, WireType wire) {
    codec::append_varint(
        (static_cast<std::uint64_t>(number) << 3U) | static_cast<std::uint64_t>(wire), output);
}

class MapLoader {
public:
    ImportLoader loader() const {
        return [this](std::string_view request, std::string_view,
                      std::string& resolved) -> Expected<std::string> {
            const std::string key(request);
            const auto it = files_.find(key);
            if (it == files_.end()) {
                return ErrorCode::IDL_IMPORT_FAILED;
            }
            resolved = key;
            return it->second;
        };
    }

    MapLoader& add(std::string path, std::string body) {
        files_.emplace(std::move(path), std::move(body));
        return *this;
    }

private:
    std::map<std::string, std::string> files_;
};

TEST(IdlProtoGapTest, Proto3ImplicitPresenceAndPackedDefaults) {
    const std::string source = R"(
        syntax = "proto3";
        message M {
          int32 count = 1;
          optional int32 explicit_count = 2;
          string text = 3;
          E kind = 4;
          repeated int32 nums = 5;
          repeated int32 unpacked = 6 [packed = false];
          Sub sub = 7;
          enum E { E_ZERO = 0; E_ONE = 1; }
          message Sub { int32 x = 1; }
        }
    )";
    Schema schema;
    ASSERT_TRUE(parse_idl(source, schema).has_value());
    const MessageDescriptor* message = schema.find_message("M");
    ASSERT_NE(message, nullptr);
    const FieldDescriptor* count = message->find_field(1);
    const FieldDescriptor* explicit_count = message->find_field(2);
    const FieldDescriptor* text = message->find_field(3);
    const FieldDescriptor* kind = message->find_field(4);
    const FieldDescriptor* nums = message->find_field(5);
    const FieldDescriptor* unpacked = message->find_field(6);
    const FieldDescriptor* sub = message->find_field(7);
    ASSERT_NE(count, nullptr);
    ASSERT_NE(explicit_count, nullptr);
    ASSERT_NE(text, nullptr);
    ASSERT_NE(kind, nullptr);
    ASSERT_NE(nums, nullptr);
    ASSERT_NE(unpacked, nullptr);
    ASSERT_NE(sub, nullptr);
    EXPECT_FALSE(count->explicit_presence);
    EXPECT_TRUE(explicit_count->explicit_presence);
    EXPECT_FALSE(text->explicit_presence);
    EXPECT_FALSE(kind->explicit_presence);
    EXPECT_TRUE(nums->packed);
    EXPECT_FALSE(unpacked->packed);
    EXPECT_TRUE(sub->explicit_presence);
    EXPECT_EQ(sub->type, FieldType::MESSAGE);
    EXPECT_EQ(sub->message_type, schema.find_message("M.Sub"));
    EXPECT_EQ(kind->type, FieldType::ENUM);
    EXPECT_EQ(kind->enum_type, schema.find_enum("M.E"));
    EXPECT_EQ(count->type, FieldType::INT32);
    EXPECT_EQ(sub->message_type->file_id, message->file_id);

    // An implicit-presence scalar at its default is omitted on the wire.
    DynamicMessage dynamic(message);
    dynamic.mutable_field(1)->set_int64(0);
    Buffer encoded;
    ASSERT_TRUE(encode_message(dynamic, encoded).has_value());
    EXPECT_TRUE(encoded.view().empty());

    // A present non-default value is written.
    dynamic.mutable_field(1)->set_int64(7);
    encoded.clear();
    ASSERT_TRUE(encode_message(dynamic, encoded).has_value());
    EXPECT_FALSE(encoded.view().empty());
}

TEST(IdlProtoGapTest, ResolvesNestedAndQualifiedTypes) {
    const std::string source = R"(
        syntax = "proto3";
        package demo;
        message Outer {
          message Inner { int32 x = 1; }
          enum Kind { KIND_ZERO = 0; KIND_ONE = 1; }
        }
        message Use {
          Outer.Inner a = 1;
          .demo.Outer.Kind b = 2;
          demo.Outer.Inner c = 3;
        }
    )";
    Schema schema;
    ASSERT_TRUE(parse_idl(source, schema).has_value());
    const MessageDescriptor* inner = schema.find_message("Outer.Inner");
    ASSERT_NE(inner, nullptr);
    EXPECT_EQ(inner, schema.find_message("demo.Outer.Inner"));
    EXPECT_EQ(inner, schema.find_message(".demo.Outer.Inner"));
    const EnumDescriptor* kind = schema.find_enum("Outer.Kind");
    ASSERT_NE(kind, nullptr);
    EXPECT_EQ(kind, schema.find_enum(".demo.Outer.Kind"));
    const MessageDescriptor* use = schema.find_message("Use");
    ASSERT_NE(use, nullptr);
    const FieldDescriptor* a = use->find_field(1);
    const FieldDescriptor* b = use->find_field(2);
    const FieldDescriptor* c = use->find_field(3);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(a->message_type, inner);
    EXPECT_EQ(b->enum_type, kind);
    EXPECT_EQ(c->message_type, inner);
}

TEST(IdlProtoGapTest, Proto2DefaultsAreValidatedAndRetained) {
    const std::string source = R"(
        syntax = "proto2";
        enum E { A = 1; B = 2; }
        message M {
          optional int32 i = 1 [default = -5];
          optional string s = 2 [default = "hi"];
          optional E e = 3 [default = B];
          optional bool flag = 4 [default = true];
          optional double ratio = 5 [default = 1.5];
        }
    )";
    Schema schema;
    ASSERT_TRUE(parse_idl(source, schema).has_value());
    const MessageDescriptor* message = schema.find_message("M");
    ASSERT_NE(message, nullptr);
    const FieldDescriptor* i = message->find_field(1);
    const FieldDescriptor* e = message->find_field(3);
    ASSERT_NE(i, nullptr);
    ASSERT_NE(e, nullptr);
    EXPECT_TRUE(i->has_default);
    EXPECT_EQ(i->default_value, "-5");
    EXPECT_TRUE(e->has_default);
    EXPECT_EQ(e->default_value, "B");

    const auto parse_fails = [](std::string_view text) {
        Schema failed;
        return !parse_idl(text, failed).has_value();
    };
    EXPECT_TRUE(parse_fails(R"(syntax = "proto3"; message M { int32 i = 1 [default = 1]; })"));
    EXPECT_TRUE(
        parse_fails(R"(syntax = "proto2"; message M { optional int32 i = 1 [default = nope]; })"));
    EXPECT_TRUE(
        parse_fails(R"(syntax = "proto2"; message M { optional uint32 i = 1 [default = -1]; })"));
    EXPECT_TRUE(
        parse_fails(R"(syntax = "proto2"; message M { repeated int32 i = 1 [default = 1]; })"));
    EXPECT_TRUE(parse_fails(
        R"(syntax = "proto2"; enum E { A = 1; } message M { optional E e = 1 [default = Z]; })"));
}

TEST(IdlProtoGapTest, ImportPublicAndWeakVisibility) {
    MapLoader files;
    files.add("c.idl", R"(syntax = "proto2"; message C { optional int32 v = 1; })");
    files.add("b.idl", R"(import public "c.idl"; message B { optional C c = 1; })");
    const std::string root = R"(
        syntax = "proto2";
        import "b.idl";
        message A { optional C c = 1; optional B b = 2; }
    )";
    Schema schema;
    ASSERT_TRUE(parse_idl(root, std::string_view("a.idl"), files.loader(), schema).has_value());
    EXPECT_NE(schema.find_message("C"), nullptr);

    MapLoader normal;
    normal.add("c.idl", R"(syntax = "proto2"; message C { optional int32 v = 1; })");
    normal.add("b.idl", R"(import "c.idl"; message B { optional C c = 1; })");
    const std::string hidden = R"(
        syntax = "proto2";
        import "b.idl";
        message A { optional C c = 1; }
    )";
    Schema hidden_schema;
    const Expected<void> hidden_result =
        parse_idl(hidden, std::string_view("a.idl"), normal.loader(), hidden_schema);
    ASSERT_FALSE(hidden_result.has_value());
    EXPECT_EQ(hidden_result.error(), ErrorCode::IDL_UNKNOWN_TYPE);

    MapLoader weak;
    const std::string weak_source = R"(
        syntax = "proto2";
        import weak "missing.idl";
        message W { optional int32 x = 1; }
    )";
    Schema weak_schema;
    EXPECT_TRUE(
        parse_idl(weak_source, std::string_view("w.idl"), weak.loader(), weak_schema).has_value());
    EXPECT_NE(weak_schema.find_message("W"), nullptr);

    weak.add("present.idl", R"(syntax = "proto2"; message Present { optional int32 x = 1; })");
    const std::string weak_present = R"(
        syntax = "proto2";
        import weak "present.idl";
        message W2 { optional Present p = 1; }
    )";
    Schema weak_present_schema;
    EXPECT_TRUE(
        parse_idl(weak_present, std::string_view("w2.idl"), weak.loader(), weak_present_schema)
            .has_value());
    EXPECT_NE(weak_present_schema.find_message("Present"), nullptr);
}

TEST(IdlProtoGapTest, Proto2ExtensionsGroupsAndWireRoundTrip) {
    const std::string source = R"(
        syntax = "proto2";
        message M {
          extensions 100 to 199;
          optional group Result = 1 {
            optional int32 x = 2;
          }
          repeated group Item = 3 {
            optional string name = 4;
          }
        }
        extend M {
          optional int32 ext = 100;
        }
        message Holder {
          message Bar { optional int32 v = 1; }
          extend M { optional Bar nested_ext = 101; }
        }
    )";
    Schema schema;
    ASSERT_TRUE(parse_idl(source, schema).has_value());
    const MessageDescriptor* message = schema.find_message("M");
    ASSERT_NE(message, nullptr);
    ASSERT_EQ(message->extension_range_count, 1U);
    EXPECT_EQ(message->extension_ranges[0].first, 100U);
    EXPECT_EQ(message->extension_ranges[0].last, 199U);
    ASSERT_EQ(message->extension_count, 2U);
    EXPECT_EQ(message->extensions[0].name, "ext");
    EXPECT_EQ(message->extensions[0].number, 100U);
    EXPECT_TRUE(message->extensions[0].is_extension);
    EXPECT_EQ(message->extensions[1].name, "nested_ext");
    EXPECT_EQ(message->extensions[1].message_type, schema.find_message("Holder.Bar"));
    const MessageDescriptor* result = schema.find_message("M.Result");
    ASSERT_NE(result, nullptr);
    const FieldDescriptor* result_field = message->find_field(1);
    ASSERT_NE(result_field, nullptr);
    EXPECT_TRUE(result_field->is_group);
    EXPECT_EQ(result_field->name, "result");
    EXPECT_EQ(result_field->message_type, result);
    const FieldDescriptor* item_field = message->find_field(3);
    ASSERT_NE(item_field, nullptr);
    EXPECT_TRUE(item_field->is_group);
    EXPECT_EQ(item_field->label, FieldLabel::REPEATED);

    // START_GROUP for field 1, x=7 inside, END_GROUP for field 1.
    DynamicMessage dynamic(message);
    DynamicMessage& group = dynamic.mutable_field(1)->mutable_message(result);
    group.mutable_field(2)->set_int64(7);
    Buffer encoded;
    ASSERT_TRUE(encode_message(dynamic, encoded).has_value());
    EXPECT_EQ(
        bytes_of({0x0B, 0x10, 0x07, 0x0C}),
        std::string(reinterpret_cast<const char*>(encoded.view().data()), encoded.view().size()));

    DynamicMessage decoded(message);
    ASSERT_TRUE(decode_message(encoded.view(), decoded).has_value());
    ASSERT_TRUE(decoded.find_field(1) != nullptr);
    ASSERT_TRUE(decoded.find_field(1)->message() != nullptr);
    EXPECT_EQ(decoded.find_field(1)->message()->find_field(2)->as_int64(), 7);

    // Unknown group fields are skipped and retained verbatim.
    Buffer unknown;
    const std::uint8_t raw[] = {0x0B, 0x10, 0x07, 0x0C, 0x10, 0x05};
    DynamicMessage with_unknown(message);
    ASSERT_TRUE(decode_message(BufferView(raw, sizeof(raw)), with_unknown).has_value());
    ASSERT_EQ(with_unknown.unknown_fields().size(), 1U);
    unknown.clear();
    ASSERT_TRUE(encode_message(with_unknown, unknown).has_value());
    EXPECT_EQ(unknown.view().size(), sizeof(raw));

    const auto parse_fails = [](std::string_view text) {
        Schema failed;
        return !parse_idl(text, failed).has_value();
    };
    EXPECT_TRUE(parse_fails(R"(syntax = "proto3"; message M { group G = 1 { int32 x = 2; } })"));
    EXPECT_TRUE(parse_fails(
        R"(syntax = "proto2"; message M { optional group lower = 1 { optional int32 x = 2; } })"));
    EXPECT_TRUE(parse_fails(R"(syntax = "proto3"; message M { extensions 100 to 200; })"));
    EXPECT_TRUE(parse_fails(
        R"(syntax = "proto2"; message M { optional group G = 1 { optional int32 x = 2; } } extend M { optional int32 e = 10; })"));
}

TEST(IdlProtoGapTest, UnknownFieldsAndUnknownEnumValuesRoundTrip) {
    const std::string source = R"(
        syntax = "proto3";
        enum E { E_ZERO = 0; E_ONE = 1; }
        message M { int32 a = 1; E e = 2; }
    )";
    Schema schema;
    ASSERT_TRUE(parse_idl(source, schema).has_value());
    const MessageDescriptor* message = schema.find_message("M");
    ASSERT_NE(message, nullptr);

    // field 1 varint 5, field 2 varint 99, unknown field 3 length "xy".
    Buffer input;
    put_tag(input, 1, WireType::VARINT);
    codec::append_varint(5, input);
    put_tag(input, 2, WireType::VARINT);
    codec::append_varint(99, input);
    put_tag(input, 3, WireType::LENGTH_DELIMITED);
    const std::uint8_t xy[] = {'x', 'y'};
    codec::append_length_prefixed(BufferView(xy, sizeof(xy)), input);
    DynamicMessage decoded(message);
    ASSERT_TRUE(decode_message(input.view(), decoded).has_value());
    ASSERT_NE(decoded.find_field(2), nullptr);
    EXPECT_EQ(decoded.find_field(2)->as_int64(), 99);
    ASSERT_EQ(decoded.unknown_fields().size(), 1U);

    Buffer reencoded;
    ASSERT_TRUE(encode_message(decoded, reencoded).has_value());
    DynamicMessage again(message);
    ASSERT_TRUE(decode_message(reencoded.view(), again).has_value());
    ASSERT_NE(again.find_field(2), nullptr);
    EXPECT_EQ(again.find_field(2)->as_int64(), 99);
    ASSERT_EQ(again.unknown_fields().size(), 1U);
    EXPECT_EQ(again.unknown_fields()[0], decoded.unknown_fields()[0]);
}

TEST(IdlProtoGapTest, GeneratorEmitsNestedProto3AndDefaultShapes) {
    const std::string proto3 = R"(
        syntax = "proto3";
        message Outer {
          int32 count = 1;
          optional int32 opt = 2;
          repeated int32 nums = 3;
          message Inner { int32 x = 1; }
          Inner inner = 4;
        }
    )";
    Schema schema;
    ASSERT_TRUE(parse_idl(proto3, schema).has_value());
    GeneratorOptions options;
    options.namespace_name = "demo";
    options.header_guard = "DEMO_HPP";
    const Expected<std::string> header = generate_header(schema, options);
    ASSERT_TRUE(header.has_value());
    EXPECT_NE(header.value().find("struct Outer_Inner"), std::string::npos);
    EXPECT_NE(header.value().find("std::int32_t count = 0;"), std::string::npos);
    EXPECT_NE(header.value().find("std::optional<std::int32_t> opt;"), std::string::npos);
    EXPECT_NE(header.value().find("std::optional<Outer_Inner> inner;"), std::string::npos);
    EXPECT_NE(header.value().find("struct Outer_Inner"), std::string::npos);

    const std::string proto2 = R"(
        syntax = "proto2";
        message M {
          optional int32 count = 1 [default = 5];
          optional group Result = 2 { optional int32 x = 3; }
        }
    )";
    Schema proto2_schema;
    ASSERT_TRUE(parse_idl(proto2, proto2_schema).has_value());
    const Expected<std::string> proto2_header = generate_header(proto2_schema, options);
    ASSERT_TRUE(proto2_header.has_value());
    EXPECT_NE(proto2_header.value().find("count_or_default() const"), std::string::npos);
    EXPECT_NE(proto2_header.value().find("std::optional<M_Result> result;"), std::string::npos);
}

}  // namespace
}  // namespace tinyrpc::idl