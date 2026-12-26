#include "tinyrpc/codec/internal/varint.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/idl/binary_codec.hpp"
#include "tinyrpc/idl/descriptor.hpp"
#include "tinyrpc/idl/dynamic_message.hpp"
#include "tinyrpc/idl/field_type.hpp"
#include "tinyrpc/idl/internal/generator.hpp"
#include "tinyrpc/idl/parser.hpp"
#include "tinyrpc/idl/schema.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

#include <gtest/gtest.h>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <ios>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

#include "map_oneof.idl.client.hpp"
#include "map_oneof.idl.hpp"
#include "map_oneof.idl.server.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::idl::decode_message;
using tinyrpc::idl::DynamicMessage;
using tinyrpc::idl::encode_message;
using tinyrpc::idl::FieldDescriptor;
using tinyrpc::idl::FieldLabel;
using tinyrpc::idl::FieldType;
using tinyrpc::idl::FieldValue;
using tinyrpc::idl::MessageDescriptor;
using tinyrpc::idl::OneofDescriptor;
using tinyrpc::idl::parse_idl;
using tinyrpc::idl::Schema;
using ::tinyrpc::idl::internal::generate_header;
using ::tinyrpc::idl::internal::GeneratorOptions;

// ---------------------------------------------------------------------------
// Hand built descriptors mirroring what the parser produces for map / oneof.
// ---------------------------------------------------------------------------

const MessageDescriptor& string_int_entry_descriptor() {
    static const FieldDescriptor fields[] = {
        {"key",
         1,
         FieldType::STRING,
         FieldLabel::OPTIONAL,
         false,
         nullptr,
         nullptr,
         FieldType::STRING,
         FieldType::INT32,
         {}},
        {"value",
         2,
         FieldType::INT32,
         FieldLabel::OPTIONAL,
         false,
         nullptr,
         nullptr,
         FieldType::STRING,
         FieldType::INT32,
         {}},
    };
    static const MessageDescriptor descriptor{"StringIntEntry", fields, 2};
    return descriptor;
}

const MessageDescriptor& string_int_map_descriptor() {
    static const FieldDescriptor fields[] = {
        {"counts",
         1,
         FieldType::MAP,
         FieldLabel::OPTIONAL,
         false,
         &string_int_entry_descriptor(),
         nullptr,
         FieldType::STRING,
         FieldType::INT32,
         {}},
    };
    static const MessageDescriptor descriptor{"StringIntMap", fields, 1};
    return descriptor;
}

const MessageDescriptor& int_string_entry_descriptor() {
    static const FieldDescriptor fields[] = {
        {"key",
         1,
         FieldType::INT32,
         FieldLabel::OPTIONAL,
         false,
         nullptr,
         nullptr,
         FieldType::INT32,
         FieldType::STRING,
         {}},
        {"value",
         2,
         FieldType::STRING,
         FieldLabel::OPTIONAL,
         false,
         nullptr,
         nullptr,
         FieldType::INT32,
         FieldType::STRING,
         {}},
    };
    static const MessageDescriptor descriptor{"IntStringEntry", fields, 2};
    return descriptor;
}

const MessageDescriptor& int_string_map_descriptor() {
    static const FieldDescriptor fields[] = {
        {"names",
         1,
         FieldType::MAP,
         FieldLabel::OPTIONAL,
         false,
         &int_string_entry_descriptor(),
         nullptr,
         FieldType::INT32,
         FieldType::STRING,
         {}},
    };
    static const MessageDescriptor descriptor{"IntStringMap", fields, 1};
    return descriptor;
}

const MessageDescriptor& choice_descriptor() {
    static const FieldDescriptor fields[] = {
        {"id", 4, FieldType::INT32, FieldLabel::OPTIONAL, false, nullptr, nullptr, FieldType::INT32,
         FieldType::INT32, "payload"},
        {"name", 5, FieldType::STRING, FieldLabel::OPTIONAL, false, nullptr, nullptr,
         FieldType::STRING, FieldType::STRING, "payload"},
    };
    static const std::uint32_t members[] = {4, 5};
    static const OneofDescriptor oneofs[] = {{"payload", members, 2}};
    static const MessageDescriptor descriptor{"Choice", fields, 2, oneofs, 1};
    return descriptor;
}

void add_string_entry(FieldValue& map_field, const std::string& key, std::int64_t value) {
    auto entry = std::make_unique<DynamicMessage>(&string_int_entry_descriptor());
    entry->mutable_field(1)->set_string(key);
    entry->mutable_field(2)->set_int64(value);
    map_field.add_element().set_message(std::move(entry));
}

void add_int_key_entry(FieldValue& map_field, std::int64_t key, const std::string& value) {
    auto entry = std::make_unique<DynamicMessage>(&int_string_entry_descriptor());
    entry->mutable_field(1)->set_int64(key);
    entry->mutable_field(2)->set_string(value);
    map_field.add_element().set_message(std::move(entry));
}

const DynamicMessage* find_string_entry(const FieldValue& map_field, std::string_view key) {
    for (std::size_t index = 0; index < map_field.element_count(); ++index) {
        const DynamicMessage* entry = map_field.element(index).message();
        if (entry != nullptr && entry->find_field(1)->as_string() == key) {
            return entry;
        }
    }
    return nullptr;
}

const DynamicMessage* find_int_key_entry(const FieldValue& map_field, std::int64_t key) {
    for (std::size_t index = 0; index < map_field.element_count(); ++index) {
        const DynamicMessage* entry = map_field.element(index).message();
        if (entry != nullptr && entry->find_field(1)->as_int64() == key) {
            return entry;
        }
    }
    return nullptr;
}

ErrorCode parse_error(std::string_view source) {
    Schema schema;
    const auto result = parse_idl(source, schema);
    return result.has_value() ? ErrorCode::OK : result.error();
}

TEST(IdlMapOneofTest, MapRoundTripsStringKeyEntries) {
    DynamicMessage message(&string_int_map_descriptor());
    FieldValue& map_field = *message.mutable_field(1);
    add_string_entry(map_field, "alpha", 1);
    add_string_entry(map_field, "beta", 2);

    Buffer encoded;
    const auto encode_result = encode_message(message, encoded);
    ASSERT_TRUE(encode_result.has_value())
        << std::string(tinyrpc::to_string(encode_result.error()));

    DynamicMessage decoded(&string_int_map_descriptor());
    const auto decode_result = decode_message(encoded.view(), decoded);
    ASSERT_TRUE(decode_result.has_value())
        << std::string(tinyrpc::to_string(decode_result.error()));

    const FieldValue& result = *decoded.mutable_field(1);
    ASSERT_EQ(result.element_count(), 2U);
    const DynamicMessage* alpha = find_string_entry(result, "alpha");
    const DynamicMessage* beta = find_string_entry(result, "beta");
    ASSERT_NE(alpha, nullptr);
    ASSERT_NE(beta, nullptr);
    EXPECT_EQ(alpha->find_field(2)->as_int64(), 1);
    EXPECT_EQ(beta->find_field(2)->as_int64(), 2);
}

TEST(IdlMapOneofTest, EmptyMapEncodesNothingAndDecodesEmpty) {
    DynamicMessage message(&string_int_map_descriptor());
    Buffer encoded;
    ASSERT_TRUE(encode_message(message, encoded).has_value());
    EXPECT_TRUE(encoded.empty());

    DynamicMessage decoded(&string_int_map_descriptor());
    ASSERT_TRUE(decode_message(BufferView(), decoded).has_value());
    EXPECT_EQ(decoded.mutable_field(1)->element_count(), 0U);
}

TEST(IdlMapOneofTest, DuplicateKeyDecodesLastWins) {
    DynamicMessage message(&string_int_map_descriptor());
    FieldValue& map_field = *message.mutable_field(1);
    add_string_entry(map_field, "alpha", 1);
    add_string_entry(map_field, "alpha", 7);

    Buffer encoded;
    ASSERT_TRUE(encode_message(message, encoded).has_value());

    DynamicMessage decoded(&string_int_map_descriptor());
    ASSERT_TRUE(decode_message(encoded.view(), decoded).has_value());

    const FieldValue& result = *decoded.mutable_field(1);
    ASSERT_EQ(result.element_count(), 1U);
    const DynamicMessage* entry = find_string_entry(result, "alpha");
    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(entry->find_field(2)->as_int64(), 7);
}

TEST(IdlMapOneofTest, MapSupportsInt32Key) {
    DynamicMessage message(&int_string_map_descriptor());
    FieldValue& map_field = *message.mutable_field(1);
    add_int_key_entry(map_field, 7, "seven");
    add_int_key_entry(map_field, 9, "nine");

    Buffer encoded;
    ASSERT_TRUE(encode_message(message, encoded).has_value());

    DynamicMessage decoded(&int_string_map_descriptor());
    ASSERT_TRUE(decode_message(encoded.view(), decoded).has_value());

    const FieldValue& result = *decoded.mutable_field(1);
    ASSERT_EQ(result.element_count(), 2U);
    const DynamicMessage* seven = find_int_key_entry(result, 7);
    const DynamicMessage* nine = find_int_key_entry(result, 9);
    ASSERT_NE(seven, nullptr);
    ASSERT_NE(nine, nullptr);
    EXPECT_EQ(seven->find_field(2)->as_string(), "seven");
    EXPECT_EQ(nine->find_field(2)->as_string(), "nine");
}

TEST(IdlMapOneofTest, OneofDecodeClearsSiblingMember) {
    // Wire carries both members: field 4 varint 42, then field 5 string "x".
    const std::uint8_t wire[] = {
        0x20, 42,       // field 4, varint 42
        0x2A, 1,  'x',  // field 5, length delimited "x"
    };

    DynamicMessage decoded(&choice_descriptor());
    const auto result = decode_message(BufferView(wire, sizeof(wire)), decoded);
    ASSERT_TRUE(result.has_value()) << std::string(tinyrpc::to_string(result.error()));

    EXPECT_FALSE(decoded.has_field(4));
    ASSERT_TRUE(decoded.has_field(5));
    EXPECT_EQ(decoded.find_field(5)->as_string(), "x");
}

TEST(IdlMapOneofTest, OneofEncodesOnlyActiveMember) {
    DynamicMessage message(&choice_descriptor());
    message.mutable_field(4)->set_int64(1);

    Buffer encoded;
    ASSERT_TRUE(encode_message(message, encoded).has_value());

    // Walk the wire tags and confirm only the active member (field 4) appears.
    BufferView rest = encoded.view();
    bool saw_id = false;
    bool saw_name = false;
    while (!rest.empty()) {
        std::uint64_t tag = 0;
        const auto consumed = ::tinyrpc::codec::internal::decode_varint(rest, tag);
        ASSERT_TRUE(consumed.has_value());
        rest = rest.drop(consumed.value());
        const std::uint32_t number = static_cast<std::uint32_t>(tag >> 3U);
        const auto wire = static_cast<tinyrpc::idl::WireType>(tag & 0x07U);
        if (number == 4) {
            saw_id = true;
        }
        if (number == 5) {
            saw_name = true;
        }
        const auto skipped = tinyrpc::idl::detail::skip_field(wire, rest);
        ASSERT_TRUE(skipped.has_value());
    }
    EXPECT_TRUE(saw_id);
    EXPECT_FALSE(saw_name);

    DynamicMessage decoded(&choice_descriptor());
    ASSERT_TRUE(decode_message(encoded.view(), decoded).has_value());
    EXPECT_TRUE(decoded.has_field(4));
    EXPECT_FALSE(decoded.has_field(5));
}

TEST(IdlMapOneofTest, SkipsUnknownFieldsNextToMap) {
    DynamicMessage message(&string_int_map_descriptor());
    add_string_entry(*message.mutable_field(1), "alpha", 1);

    Buffer encoded;
    ASSERT_TRUE(encode_message(message, encoded).has_value());

    Buffer extended;
    extended.append(encoded.view());
    ::tinyrpc::codec::internal::append_varint((500ULL << 3U) | 0U, extended);
    ::tinyrpc::codec::internal::append_varint(1234, extended);

    DynamicMessage decoded(&string_int_map_descriptor());
    ASSERT_TRUE(decode_message(extended.view(), decoded).has_value());
    EXPECT_EQ(decoded.mutable_field(1)->element_count(), 1U);
}

TEST(IdlMapOneofTest, RejectsTooManyMapEntries) {
    DynamicMessage message(&string_int_map_descriptor());
    FieldValue& map_field = *message.mutable_field(1);
    for (std::size_t index = 0; index < tinyrpc::MESSAGE_MAX_MAP_ENTRIES + 1; ++index) {
        add_string_entry(map_field, "k", static_cast<std::int64_t>(index));
    }
    Buffer encoded;
    const auto result = encode_message(message, encoded);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(IdlMapOneofTest, ParserParsesMapAndOneof) {
    constexpr std::string_view source = R"IDL(
message A {
    map<string, int32> m = 1;
    oneof c {
        int32 a = 2;
        string b = 3;
    }
}
)IDL";
    Schema schema;
    ASSERT_TRUE(parse_idl(source, schema).has_value());

    const MessageDescriptor* message = schema.find_message("A");
    ASSERT_NE(message, nullptr);
    const FieldDescriptor* map_field = message->find_field(1);
    ASSERT_NE(map_field, nullptr);
    EXPECT_EQ(map_field->type, FieldType::MAP);
    EXPECT_EQ(map_field->key_type, FieldType::STRING);
    EXPECT_EQ(map_field->value_type, FieldType::INT32);
    ASSERT_NE(map_field->message_type, nullptr);
    EXPECT_EQ(map_field->message_type->field_count, 2U);

    const FieldDescriptor* member_a = message->find_field(2);
    ASSERT_NE(member_a, nullptr);
    EXPECT_EQ(member_a->oneof_name, "c");
    const FieldDescriptor* member_b = message->find_field(3);
    ASSERT_NE(member_b, nullptr);
    EXPECT_EQ(member_b->oneof_name, "c");

    const OneofDescriptor* oneof = message->find_oneof("c");
    ASSERT_NE(oneof, nullptr);
    ASSERT_EQ(oneof->member_count, 2U);
    EXPECT_EQ(oneof->members[0], 2U);
    EXPECT_EQ(oneof->members[1], 3U);
}

TEST(IdlMapOneofTest, ParserRejectsInvalidMapKeyType) {
    EXPECT_EQ(parse_error("message A { map<float, int32> m = 1; }"),
              ErrorCode::IDL_INVALID_MAP_KEY_TYPE);
    EXPECT_EQ(parse_error("message A { map<double, int32> m = 1; }"),
              ErrorCode::IDL_INVALID_MAP_KEY_TYPE);
    EXPECT_EQ(parse_error("message A { map<bytes, int32> m = 1; }"),
              ErrorCode::IDL_INVALID_MAP_KEY_TYPE);
    EXPECT_EQ(parse_error("message Meta { optional string x = 1; }"
                          "message A { map<Meta, int32> m = 1; }"),
              ErrorCode::IDL_INVALID_MAP_KEY_TYPE);
}

TEST(IdlMapOneofTest, ParserRejectsMalformedOneof) {
    EXPECT_EQ(parse_error("message A { oneof c { int32 a = ; } }"), ErrorCode::IDL_SYNTAX_ERROR);
    EXPECT_EQ(parse_error("message A { oneof c { int32 a = 1; string b = 2; }"),
              ErrorCode::IDL_SYNTAX_ERROR);
}

TEST(IdlMapOneofTest, GeneratorEmitsMapAndOneofTypes) {
    constexpr std::string_view source = R"IDL(
message EntryMeta {
    optional string label = 1;
}
message Record {
    map<string, int32> counts = 1;
    oneof payload {
        int32 id = 2;
        string name = 3;
        EntryMeta meta = 4;
    }
}
)IDL";
    Schema schema;
    ASSERT_TRUE(parse_idl(source, schema).has_value());

    ::tinyrpc::idl::internal::GeneratorOptions options;
    options.namespace_name = "demo::features";
    options.header_guard = "TINYRPC_GENERATED_FEATURES_HPP_";
    options.source_name = "map_oneof.idl";
    const auto generated = ::tinyrpc::idl::internal::generate_header(schema, options);
    ASSERT_TRUE(generated.has_value()) << std::string(tinyrpc::to_string(generated.error()));

    EXPECT_NE(generated.value().find("std::map<std::string, std::int32_t> counts;"),
              std::string::npos);
    EXPECT_NE(generated.value().find("std::optional<std::int32_t> id;"), std::string::npos);
    EXPECT_NE(generated.value().find("std::optional<std::string> name;"), std::string::npos);
}

const MessageDescriptor& dangling_message_field_descriptor() {
    static const FieldDescriptor fields[] = {
        {"child",
         1,
         FieldType::MESSAGE,
         FieldLabel::OPTIONAL,
         false,
         nullptr,
         nullptr,
         FieldType::INT32,
         FieldType::INT32,
         {}},
    };
    static const MessageDescriptor descriptor{"DanglingChild", fields, 1};
    return descriptor;
}

const MessageDescriptor& dangling_map_value_descriptor() {
    static const FieldDescriptor entry_fields[] = {
        {"key",
         1,
         FieldType::STRING,
         FieldLabel::OPTIONAL,
         false,
         nullptr,
         nullptr,
         FieldType::STRING,
         FieldType::INT32,
         {}},
        {"value",
         2,
         FieldType::MESSAGE,
         FieldLabel::OPTIONAL,
         false,
         nullptr,
         nullptr,
         FieldType::STRING,
         FieldType::INT32,
         {}},
    };
    static const MessageDescriptor entry{"DanglingMapValueEntry", entry_fields, 2};
    static const FieldDescriptor fields[] = {
        {"items",
         1,
         FieldType::MAP,
         FieldLabel::OPTIONAL,
         false,
         &entry,
         nullptr,
         FieldType::STRING,
         FieldType::INT32,
         {}},
    };
    static const MessageDescriptor descriptor{"DanglingMapValue", fields, 1};
    return descriptor;
}

TEST(IdlMapOneofTest, GeneratorRefusesTypesItCannotName) {
    // A MESSAGE field and a map's message value both have to name a descriptor; the emitters
    // spell the type out, so one that does not is refused before anything is written.
    EXPECT_EQ(::tinyrpc::idl::internal::detail::validate_message_types(
                  dangling_message_field_descriptor())
                  .error(),
              ErrorCode::IDL_UNKNOWN_TYPE);
    EXPECT_EQ(
        ::tinyrpc::idl::internal::detail::validate_message_types(dangling_map_value_descriptor())
            .error(),
        ErrorCode::IDL_UNKNOWN_TYPE);
    // A schema the parser produced always resolves its types, so it passes.
    EXPECT_TRUE(
        ::tinyrpc::idl::internal::detail::validate_message_types(string_int_map_descriptor())
            .has_value());
}

TEST(IdlMapOneofTest, AMapEntryThatOmitsItsKeyReadsBackAsTheDefaultKey) {
    // One entry carrying only value = 42. A peer may leave the key out, and protobuf reads that
    // as the key type's default, so the entry is kept and its key reads as "" - the message is
    // not refused for it.
    const std::uint8_t wire[] = {0x0A, 0x02, 0x10, 42};

    DynamicMessage decoded(&string_int_map_descriptor());
    const auto result = decode_message(BufferView(wire, sizeof(wire)), decoded);
    ASSERT_TRUE(result.has_value()) << std::string(tinyrpc::to_string(result.error()));

    ASSERT_EQ(decoded.find_field(1)->element_count(), 1U);
    const DynamicMessage* entry = decoded.find_field(1)->element(0).message();
    ASSERT_NE(entry, nullptr);
    EXPECT_FALSE(entry->find_field(1)->has_value());
    EXPECT_EQ(entry->find_field(1)->as_string_view(), std::string_view{});
    EXPECT_EQ(entry->find_field(2)->as_int64(), 42);
}

TEST(IdlMapOneofTest, AKeylessEntryMergesIntoTheDefaultKey) {
    // An entry with no key, then one with an explicit "": both name the same key, so the
    // last-wins rule that governs duplicates applies and the map still holds a single entry.
    const std::uint8_t wire[] = {0x0A, 0x02, 0x10, 42, 0x0A, 0x04, 0x0A, 0x00, 0x10, 7};

    DynamicMessage decoded(&string_int_map_descriptor());
    const auto result = decode_message(BufferView(wire, sizeof(wire)), decoded);
    ASSERT_TRUE(result.has_value()) << std::string(tinyrpc::to_string(result.error()));

    ASSERT_EQ(decoded.find_field(1)->element_count(), 1U);
    const DynamicMessage* entry = decoded.find_field(1)->element(0).message();
    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(entry->find_field(2)->as_int64(), 7);
}

}  // namespace

// ---- merged from tests/idl_map_oneof_generated_test.cpp ----

namespace idl_map_oneof_generated_test {

using demo::features::EntryMeta;
using demo::features::FeatureRecord;
using tinyrpc::Buffer;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;

class FeatureServiceImpl : public demo::features::FeatureService {
public:
    Expected<FeatureRecord> Store(const FeatureRecord& request) override { return request; }
};

std::string load_idl() {
    std::ifstream stream(TINYRPC_TEST_FEATURES_IDL_PATH, std::ios::binary);
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    return buffer.str();
}

TEST(IdlcFeaturesGeneratedTest, RoundTripsMapsAndOneof) {
    tinyrpc::idl::Schema schema;
    const auto parsed = tinyrpc::idl::parse_idl(load_idl(), schema);
    ASSERT_TRUE(parsed.has_value()) << std::string(tinyrpc::to_string(parsed.error()));

    FeatureRecord record;
    record.string_counts = {{"alpha", 1}, {"beta", 2}};
    record.names_by_id = {{7, "seven"}};
    EntryMeta meta;
    meta.label = "first-meta";
    record.metas = {{"first", meta}};
    record.name = "hello";

    Buffer encoded;
    const auto encoded_result = demo::features::encode(record, schema, encoded);
    ASSERT_TRUE(encoded_result.has_value())
        << std::string(tinyrpc::to_string(encoded_result.error()));

    FeatureRecord decoded;
    const auto decoded_result = demo::features::decode(encoded.view(), schema, decoded);
    ASSERT_TRUE(decoded_result.has_value())
        << std::string(tinyrpc::to_string(decoded_result.error()));

    ASSERT_EQ(decoded.string_counts.size(), 2U);
    EXPECT_EQ(decoded.string_counts["alpha"], 1);
    EXPECT_EQ(decoded.string_counts["beta"], 2);

    ASSERT_EQ(decoded.names_by_id.size(), 1U);
    EXPECT_EQ(decoded.names_by_id[7], "seven");

    ASSERT_EQ(decoded.metas.size(), 1U);
    EXPECT_EQ(decoded.metas.at("first").label, "first-meta");

    EXPECT_EQ(decoded.name, "hello");
    EXPECT_FALSE(decoded.id.has_value());
    EXPECT_FALSE(decoded.meta.has_value());
}

TEST(IdlcFeaturesGeneratedTest, ClientCallsServerDispatcher) {
    tinyrpc::idl::Schema schema;
    ASSERT_TRUE(tinyrpc::idl::parse_idl(load_idl(), schema).has_value());

    FeatureServiceImpl service;
    demo::features::FeatureServiceDispatcher dispatcher(service, schema);
    demo::features::FeatureServiceClient client(
        [&dispatcher](std::string_view service_name, std::string_view method,
                      tinyrpc::BufferView request) {
            EXPECT_EQ(service_name, demo::features::FeatureServiceClient::service_name());
            return dispatcher.dispatch(method, request);
        },
        schema);

    FeatureRecord request;
    request.names_by_id = {{9, "nine"}};
    request.id = 42;

    const auto response = client.Store(request);
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response->id, 42);
    EXPECT_FALSE(response->name.has_value());
    ASSERT_EQ(response->names_by_id.size(), 1U);
    EXPECT_EQ(response->names_by_id.at(9), "nine");
}

TEST(IdlcFeaturesGeneratedTest, AMapEntryThatOmitsItsValueDecodesToADefault) {
    tinyrpc::idl::Schema schema;
    ASSERT_TRUE(tinyrpc::idl::parse_idl(load_idl(), schema).has_value());

    // field 3 (metas) carries one entry with a key and no value. protobuf fills the value type's
    // default, which for map<string, EntryMeta> is an empty EntryMeta; the entry is not dropped
    // and the message is not refused.
    const std::uint8_t wire[] = {0x1A, 0x03, 0x0A, 0x01, 'k'};

    FeatureRecord decoded;
    const auto result =
        demo::features::decode(tinyrpc::BufferView(wire, sizeof(wire)), schema, decoded);
    ASSERT_TRUE(result.has_value()) << std::string(tinyrpc::to_string(result.error()));
    ASSERT_EQ(decoded.metas.size(), 1U);
    EXPECT_FALSE(decoded.metas.at("k").label.has_value());
}

TEST(IdlcFeaturesGeneratedTest, AMapEntryThatOmitsItsKeyDecodesToTheDefaultKey) {
    tinyrpc::idl::Schema schema;
    ASSERT_TRUE(tinyrpc::idl::parse_idl(load_idl(), schema).has_value());

    // field 1 (string_counts) carries one entry with only a value: the key reads as "".
    const std::uint8_t wire[] = {0x0A, 0x02, 0x10, 42};

    FeatureRecord decoded;
    const auto result =
        demo::features::decode(tinyrpc::BufferView(wire, sizeof(wire)), schema, decoded);
    ASSERT_TRUE(result.has_value()) << std::string(tinyrpc::to_string(result.error()));
    ASSERT_EQ(decoded.string_counts.size(), 1U);
    EXPECT_EQ(decoded.string_counts.at(""), 42);
}

}  // namespace idl_map_oneof_generated_test
