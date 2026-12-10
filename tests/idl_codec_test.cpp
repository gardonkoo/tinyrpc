#include "tinyrpc/idl/binary_codec.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

#include <gtest/gtest.h>

#include "tinyrpc/codec/varint.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/idl/descriptor.hpp"
#include "tinyrpc/idl/dynamic_message.hpp"
#include "tinyrpc/idl/field_type.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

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

const MessageDescriptor& nested_descriptor() {
    static const FieldDescriptor fields[] = {
        {"name", 1, FieldType::STRING, FieldLabel::REQUIRED, false, nullptr},
        {"id", 2, FieldType::INT32, FieldLabel::OPTIONAL, false, nullptr},
    };
    static const MessageDescriptor descriptor{"Nested", fields, 2};
    return descriptor;
}

const MessageDescriptor& all_types_descriptor() {
    static const FieldDescriptor fields[] = {
        {"flag", 1, FieldType::BOOL, FieldLabel::OPTIONAL, false, nullptr},
        {"count32", 2, FieldType::INT32, FieldLabel::OPTIONAL, false, nullptr},
        {"count64", 3, FieldType::INT64, FieldLabel::OPTIONAL, false, nullptr},
        {"limit32", 4, FieldType::UINT32, FieldLabel::OPTIONAL, false, nullptr},
        {"limit64", 5, FieldType::UINT64, FieldLabel::OPTIONAL, false, nullptr},
        {"delta32", 6, FieldType::SINT32, FieldLabel::OPTIONAL, false, nullptr},
        {"delta64", 7, FieldType::SINT64, FieldLabel::OPTIONAL, false, nullptr},
        {"crc32", 8, FieldType::FIXED32, FieldLabel::OPTIONAL, false, nullptr},
        {"cookie", 9, FieldType::FIXED64, FieldLabel::OPTIONAL, false, nullptr},
        {"offset32", 10, FieldType::SFIXED32, FieldLabel::OPTIONAL, false, nullptr},
        {"offset64", 11, FieldType::SFIXED64, FieldLabel::OPTIONAL, false, nullptr},
        {"ratio", 12, FieldType::FLOAT, FieldLabel::OPTIONAL, false, nullptr},
        {"precise", 13, FieldType::DOUBLE, FieldLabel::OPTIONAL, false, nullptr},
        {"label", 14, FieldType::STRING, FieldLabel::OPTIONAL, false, nullptr},
        {"blob", 15, FieldType::BYTES, FieldLabel::OPTIONAL, false, nullptr},
        {"state", 16, FieldType::ENUM, FieldLabel::OPTIONAL, false, nullptr},
        {"nested", 17, FieldType::MESSAGE, FieldLabel::OPTIONAL, false, &nested_descriptor()},
        {"numbers", 18, FieldType::INT32, FieldLabel::REPEATED, true, nullptr},
        {"tags", 19, FieldType::STRING, FieldLabel::REPEATED, false, nullptr},
        {"children", 20, FieldType::MESSAGE, FieldLabel::REPEATED, false, &nested_descriptor()},
        {"maybe", 21, FieldType::INT32, FieldLabel::OPTIONAL, false, nullptr},
    };
    static const MessageDescriptor descriptor{"AllTypes", fields, 21};
    return descriptor;
}

const MessageDescriptor& node_descriptor() {
    static FieldDescriptor fields[] = {
        {"value", 1, FieldType::STRING, FieldLabel::OPTIONAL, false, nullptr},
        {"child", 2, FieldType::MESSAGE, FieldLabel::OPTIONAL, false, nullptr},
    };
    static MessageDescriptor descriptor{"Node", fields, 2};
    fields[1].message_type = &descriptor;
    return descriptor;
}

const MessageDescriptor& single_int32_descriptor() {
    static const FieldDescriptor fields[] = {
        {"value", 1, FieldType::INT32, FieldLabel::OPTIONAL, false, nullptr},
    };
    static const MessageDescriptor descriptor{"SingleInt32", fields, 1};
    return descriptor;
}

const MessageDescriptor& single_bool_descriptor() {
    static const FieldDescriptor fields[] = {
        {"flag", 1, FieldType::BOOL, FieldLabel::OPTIONAL, false, nullptr},
    };
    static const MessageDescriptor descriptor{"SingleBool", fields, 1};
    return descriptor;
}

const MessageDescriptor& numbers_packed_descriptor() {
    static const FieldDescriptor fields[] = {
        {"value", 1, FieldType::INT32, FieldLabel::REPEATED, true, nullptr},
    };
    static const MessageDescriptor descriptor{"NumbersPacked", fields, 1};
    return descriptor;
}

const MessageDescriptor& numbers_plain_descriptor() {
    static const FieldDescriptor fields[] = {
        {"value", 1, FieldType::INT32, FieldLabel::REPEATED, false, nullptr},
    };
    static const MessageDescriptor descriptor{"NumbersPlain", fields, 1};
    return descriptor;
}

const MessageDescriptor& single_string_descriptor() {
    static const FieldDescriptor fields[] = {
        {"text", 1, FieldType::STRING, FieldLabel::OPTIONAL, false, nullptr},
    };
    static const MessageDescriptor descriptor{"SingleString", fields, 1};
    return descriptor;
}

void fill_all_types(DynamicMessage& message) {
    message.mutable_field(1)->set_bool(true);
    message.mutable_field(2)->set_int64(-42);
    message.mutable_field(3)->set_int64(INT64_MIN);
    message.mutable_field(4)->set_uint64(4000000000ULL);
    message.mutable_field(5)->set_uint64(UINT64_MAX);
    message.mutable_field(6)->set_int64(-123456);
    message.mutable_field(7)->set_int64(-9876543210LL);
    message.mutable_field(8)->set_uint64(0xDEADBEEFULL);
    message.mutable_field(9)->set_uint64(0x0123456789ABCDEFULL);
    message.mutable_field(10)->set_int64(-7);
    message.mutable_field(11)->set_int64(-8);
    message.mutable_field(12)->set_double(1.5);
    message.mutable_field(13)->set_double(2.718281828459045);
    message.mutable_field(14)->set_string("hello");
    message.mutable_field(15)->set_bytes(std::string("\x00\x01\xFF", 3));
    message.mutable_field(16)->set_int64(2);

    DynamicMessage& nested = message.mutable_field(17)->mutable_message(&nested_descriptor());
    nested.mutable_field(1)->set_string("child");
    nested.mutable_field(2)->set_int64(7);

    FieldValue& numbers = *message.mutable_field(18);
    numbers.add_element().set_int64(1);
    numbers.add_element().set_int64(-2);
    numbers.add_element().set_int64(300);

    FieldValue& tags = *message.mutable_field(19);
    tags.add_element().set_string("alpha");
    tags.add_element().set_string("beta");

    FieldValue& children = *message.mutable_field(20);
    DynamicMessage& first = children.add_element().mutable_message(&nested_descriptor());
    first.mutable_field(1)->set_string("first");
    DynamicMessage& second = children.add_element().mutable_message(&nested_descriptor());
    second.mutable_field(1)->set_string("second");
    second.mutable_field(2)->set_int64(2);
}

TEST(IdlCodecTest, RoundTripsAllScalarAndCompositeTypes) {
    DynamicMessage message(&all_types_descriptor());
    fill_all_types(message);

    Buffer encoded;
    const auto encode_result = encode_message(message, encoded);
    ASSERT_TRUE(encode_result.has_value())
        << std::string(tinyrpc::to_string(encode_result.error()));

    DynamicMessage decoded(&all_types_descriptor());
    const auto decode_result = decode_message(encoded.view(), decoded);
    ASSERT_TRUE(decode_result.has_value())
        << std::string(tinyrpc::to_string(decode_result.error()));

    EXPECT_TRUE(decoded.mutable_field(1)->as_bool());
    EXPECT_EQ(decoded.mutable_field(2)->as_int64(), -42);
    EXPECT_EQ(decoded.mutable_field(3)->as_int64(), INT64_MIN);
    EXPECT_EQ(decoded.mutable_field(4)->as_uint64(), 4000000000ULL);
    EXPECT_EQ(decoded.mutable_field(5)->as_uint64(), UINT64_MAX);
    EXPECT_EQ(decoded.mutable_field(6)->as_int64(), -123456);
    EXPECT_EQ(decoded.mutable_field(7)->as_int64(), -9876543210LL);
    EXPECT_EQ(decoded.mutable_field(8)->as_uint64(), 0xDEADBEEFULL);
    EXPECT_EQ(decoded.mutable_field(9)->as_uint64(), 0x0123456789ABCDEFULL);
    EXPECT_EQ(decoded.mutable_field(10)->as_int64(), -7);
    EXPECT_EQ(decoded.mutable_field(11)->as_int64(), -8);
    EXPECT_FLOAT_EQ(static_cast<float>(decoded.mutable_field(12)->as_double()), 1.5F);
    EXPECT_DOUBLE_EQ(decoded.mutable_field(13)->as_double(), 2.718281828459045);
    EXPECT_EQ(decoded.mutable_field(14)->as_string(), "hello");
    EXPECT_EQ(decoded.mutable_field(15)->as_string(), std::string("\x00\x01\xFF", 3));
    EXPECT_EQ(decoded.mutable_field(16)->as_int64(), 2);

    const DynamicMessage* nested = decoded.mutable_field(17)->message();
    ASSERT_NE(nested, nullptr);
    EXPECT_EQ(nested->find_field(1)->as_string(), "child");
    EXPECT_EQ(nested->find_field(2)->as_int64(), 7);

    const FieldValue& numbers = *decoded.mutable_field(18);
    ASSERT_EQ(numbers.element_count(), 3U);
    EXPECT_EQ(numbers.element(0).as_int64(), 1);
    EXPECT_EQ(numbers.element(1).as_int64(), -2);
    EXPECT_EQ(numbers.element(2).as_int64(), 300);

    const FieldValue& tags = *decoded.mutable_field(19);
    ASSERT_EQ(tags.element_count(), 2U);
    EXPECT_EQ(tags.element(0).as_string(), "alpha");
    EXPECT_EQ(tags.element(1).as_string(), "beta");

    const FieldValue& children = *decoded.mutable_field(20);
    ASSERT_EQ(children.element_count(), 2U);
    EXPECT_EQ(children.element(0).message()->find_field(1)->as_string(), "first");
    EXPECT_EQ(children.element(1).message()->find_field(1)->as_string(), "second");
    EXPECT_EQ(children.element(1).message()->find_field(2)->as_int64(), 2);
}

TEST(IdlCodecTest, DoesNotEncodeAbsentOptionalFields) {
    DynamicMessage message(&all_types_descriptor());
    Buffer encoded;
    ASSERT_TRUE(encode_message(message, encoded).has_value());
    EXPECT_TRUE(encoded.empty());

    DynamicMessage decoded(&all_types_descriptor());
    ASSERT_TRUE(decode_message(BufferView(), decoded).has_value());
    EXPECT_FALSE(decoded.has_field(1));
}

TEST(IdlCodecTest, ValidatesRequiredFieldsOnEncodeAndDecode) {
    DynamicMessage message(&nested_descriptor());
    Buffer encoded;
    const auto encode_result = encode_message(message, encoded);
    ASSERT_FALSE(encode_result.has_value());
    EXPECT_EQ(encode_result.error(), ErrorCode::MESSAGE_MISSING_REQUIRED_FIELD);
    EXPECT_TRUE(encoded.empty());

    DynamicMessage decoded(&nested_descriptor());
    const auto decode_result = decode_message(BufferView(), decoded);
    ASSERT_FALSE(decode_result.has_value());
    EXPECT_EQ(decode_result.error(), ErrorCode::MESSAGE_MISSING_REQUIRED_FIELD);
}

TEST(IdlCodecTest, ValidatesNestedRequiredFields) {
    DynamicMessage message(&all_types_descriptor());
    message.mutable_field(17)->mutable_message(&nested_descriptor());

    Buffer encoded;
    const auto result = encode_message(message, encoded);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::MESSAGE_MISSING_REQUIRED_FIELD);
}

TEST(IdlCodecTest, SkipsUnknownFields) {
    DynamicMessage message(&all_types_descriptor());
    fill_all_types(message);

    Buffer encoded;
    ASSERT_TRUE(encode_message(message, encoded).has_value());

    Buffer extended;
    extended.append(encoded.view());
    tinyrpc::codec::append_varint((500ULL << 3U) | 0U, extended);
    tinyrpc::codec::append_varint(1234, extended);

    DynamicMessage decoded(&all_types_descriptor());
    const auto result = decode_message(extended.view(), decoded);
    ASSERT_TRUE(result.has_value()) << std::string(tinyrpc::to_string(result.error()));
    EXPECT_EQ(decoded.mutable_field(14)->as_string(), "hello");
}

TEST(IdlCodecTest, RejectsWireTypeMismatch) {
    const std::uint8_t data[] = {0x0A, 0x01, 'x'};  // field 1, length delimited
    DynamicMessage decoded(&single_bool_descriptor());
    const auto result = decode_message(BufferView(data, sizeof(data)), decoded);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::MESSAGE_WIRE_TYPE_MISMATCH);
}

TEST(IdlCodecTest, RejectsInvalidTagAndWireType) {
    const std::uint8_t zero_tag[] = {0x00};
    DynamicMessage decoded(&single_bool_descriptor());
    const auto zero_result = decode_message(BufferView(zero_tag, sizeof(zero_tag)), decoded);
    ASSERT_FALSE(zero_result.has_value());
    EXPECT_EQ(zero_result.error(), ErrorCode::MESSAGE_INVALID_TAG);

    const std::uint8_t group_wire[] = {0x0B};  // field 1, deprecated group wire type
    const auto group_result = decode_message(BufferView(group_wire, sizeof(group_wire)), decoded);
    ASSERT_FALSE(group_result.has_value());
    EXPECT_EQ(group_result.error(), ErrorCode::MESSAGE_INVALID_WIRE_TYPE);
}

TEST(IdlCodecTest, RejectsTruncatedInput) {
    DynamicMessage message(&all_types_descriptor());
    fill_all_types(message);
    Buffer encoded;
    ASSERT_TRUE(encode_message(message, encoded).has_value());

    DynamicMessage decoded(&all_types_descriptor());
    const auto result = decode_message(encoded.view().first(encoded.size() - 1), decoded);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::TRUNCATED);
}

TEST(IdlCodecTest, AcceptsPackedAndUnpackedRepeatedFields) {
    DynamicMessage packed(&numbers_packed_descriptor());
    packed.mutable_field(1)->add_element().set_int64(1);
    packed.mutable_field(1)->add_element().set_int64(-2);
    packed.mutable_field(1)->add_element().set_int64(3);
    Buffer packed_bytes;
    ASSERT_TRUE(encode_message(packed, packed_bytes).has_value());

    DynamicMessage from_packed(&numbers_plain_descriptor());
    ASSERT_TRUE(decode_message(packed_bytes.view(), from_packed).has_value());
    ASSERT_EQ(from_packed.mutable_field(1)->element_count(), 3U);
    EXPECT_EQ(from_packed.mutable_field(1)->element(1).as_int64(), -2);

    DynamicMessage plain(&numbers_plain_descriptor());
    plain.mutable_field(1)->add_element().set_int64(1);
    plain.mutable_field(1)->add_element().set_int64(-2);
    plain.mutable_field(1)->add_element().set_int64(3);
    Buffer plain_bytes;
    ASSERT_TRUE(encode_message(plain, plain_bytes).has_value());
    EXPECT_GT(plain_bytes.size(), packed_bytes.size());

    DynamicMessage from_plain(&numbers_packed_descriptor());
    ASSERT_TRUE(decode_message(plain_bytes.view(), from_plain).has_value());
    ASSERT_EQ(from_plain.mutable_field(1)->element_count(), 3U);
    EXPECT_EQ(from_plain.mutable_field(1)->element(2).as_int64(), 3);
}

TEST(IdlCodecTest, RejectsValueOutOfRange) {
    const std::uint8_t overflow_uint32[] = {0x08, 0xFF, 0xFF, 0xFF, 0xFF, 0x7F};
    static const FieldDescriptor fields[] = {
        {"value", 1, FieldType::UINT32, FieldLabel::OPTIONAL, false, nullptr},
    };
    static const MessageDescriptor descriptor{"SingleUint32", fields, 1};
    DynamicMessage decoded(&descriptor);
    const auto overflow_result =
        decode_message(BufferView(overflow_uint32, sizeof(overflow_uint32)), decoded);
    ASSERT_FALSE(overflow_result.has_value());
    EXPECT_EQ(overflow_result.error(), ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH);

    const std::uint8_t non_canonical_bool[] = {0x08, 0x02};
    DynamicMessage bool_message(&single_bool_descriptor());
    const auto bool_result =
        decode_message(BufferView(non_canonical_bool, sizeof(non_canonical_bool)), bool_message);
    ASSERT_FALSE(bool_result.has_value());
    EXPECT_EQ(bool_result.error(), ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH);
}

TEST(IdlCodecTest, RejectsOutOfRangeEncodeValues) {
    DynamicMessage message(&single_int32_descriptor());
    message.mutable_field(1)->set_int64(static_cast<std::int64_t>(INT32_MAX) + 1);
    Buffer encoded;
    const auto result = encode_message(message, encoded);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH);
}

TEST(IdlCodecTest, NegativeInt32UsesTenByteVarint) {
    DynamicMessage message(&single_int32_descriptor());
    message.mutable_field(1)->set_int64(-1);
    Buffer encoded;
    ASSERT_TRUE(encode_message(message, encoded).has_value());
    EXPECT_EQ(encoded.size(), 11U);  // one tag byte plus a sign extended varint

    DynamicMessage decoded(&single_int32_descriptor());
    ASSERT_TRUE(decode_message(encoded.view(), decoded).has_value());
    EXPECT_EQ(decoded.mutable_field(1)->as_int64(), -1);
}

TEST(IdlCodecTest, RejectsOversizedString) {
    DynamicMessage message(&single_string_descriptor());
    message.mutable_field(1)->set_string(std::string(tinyrpc::MESSAGE_MAX_STRING_BYTES + 1, 'x'));
    Buffer encoded;
    const auto result = encode_message(message, encoded);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(IdlCodecTest, RejectsTooManyRepeatedElements) {
    DynamicMessage message(&numbers_packed_descriptor());
    for (std::size_t index = 0; index < tinyrpc::MESSAGE_MAX_REPEATED_ELEMENTS + 1; ++index) {
        message.mutable_field(1)->add_element().set_int64(1);
    }
    Buffer encoded;
    const auto result = encode_message(message, encoded);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(IdlCodecTest, RejectsExcessiveNesting) {
    DynamicMessage root(&node_descriptor());
    DynamicMessage* current = &root;
    for (std::size_t depth = 0; depth < tinyrpc::MESSAGE_MAX_NESTING_DEPTH + 2; ++depth) {
        current->mutable_field(1)->set_string("level");
        current = &current->mutable_field(2)->mutable_message(&node_descriptor());
    }

    Buffer encoded;
    const auto result = encode_message(root, encoded);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::LIMIT_EXCEEDED);
}

}  // namespace
