#include "tinyrpc/codec/internal/varint.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/idl/binary_codec.hpp"
#include "tinyrpc/idl/descriptor.hpp"
#include "tinyrpc/idl/dynamic_message.hpp"
#include "tinyrpc/idl/field_type.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

#include <gtest/gtest.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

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

// One field value lives in the space of one: its representations are exclusive, so they share a
// union instead of each owning a member. The bound is what CI's standard libraries produce — 40
// bytes where std::string is 32, 32 where it is 24 — so anything larger means a member was added
// beside the union rather than inside it.
static_assert(sizeof(FieldValue) <= 40, "a field value grew past one representation's worth");
static_assert(sizeof(DynamicMessage) <= 384, "the inline field table grew with it");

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
    ::tinyrpc::codec::internal::append_varint((500ULL << 3U) | 0U, extended);
    ::tinyrpc::codec::internal::append_varint(1234, extended);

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

TEST(IdlCodecTest, KeepsOneRepresentationWhenAValueChangesShape) {
    FieldValue value;
    value.set_string(std::string(64, 'x'));
    EXPECT_EQ(value.as_string_view().size(), 64U);

    // A repeated field takes the place of the string rather than sitting beside it, which is
    // what makes one representation's worth of storage enough.
    value.add_element().set_int64(7);
    EXPECT_EQ(value.element_count(), 1U);
    EXPECT_TRUE(value.as_string_view().empty());

    value.set_borrowed_string(std::string_view("view"));
    EXPECT_TRUE(value.is_borrowed());
    EXPECT_TRUE(value.as_string().empty());

    FieldValue copied(value);
    EXPECT_EQ(copied.as_string_view(), "view");
    FieldValue moved(std::move(copied));
    EXPECT_EQ(moved.as_string_view(), "view");

    moved.mutable_string().append("-materialised");
    EXPECT_FALSE(moved.is_borrowed());
    EXPECT_EQ(moved.as_string_view(), "view-materialised");

    moved.clear();
    EXPECT_FALSE(moved.has_value());
    EXPECT_EQ(moved.element_count(), 0U);
    EXPECT_TRUE(moved.as_string_view().empty());
}

TEST(IdlCodecTest, LeavesTheBufferAtItsPreviousLengthWhenEncodingFails) {
    DynamicMessage message(&all_types_descriptor());
    message.mutable_field(1)->set_bool(true);
    message.mutable_field(2)->set_int64(static_cast<std::int64_t>(INT32_MAX) + 1);

    Buffer output;
    output.append(std::string_view("already here"));
    const std::size_t before = output.size();

    // The bad value sits behind a good field, so the encoder has already written bytes by the
    // time it refuses: those bytes must not survive the failure.
    const tinyrpc::Expected<void> encoded = encode_message(message, output);
    ASSERT_FALSE(encoded.has_value());
    EXPECT_EQ(encoded.error(), ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH);
    EXPECT_EQ(output.size(), before);
    EXPECT_EQ(output.view().as_string_view(), std::string_view("already here"));
}

const MessageDescriptor& borrowed_string_descriptor() {
    static FieldDescriptor fields[] = {
        {"text", 1, FieldType::STRING, FieldLabel::REQUIRED, false, nullptr},
        {"note", 2, FieldType::STRING, FieldLabel::OPTIONAL, false, nullptr},
    };
    static const MessageDescriptor descriptor{"BorrowedString", fields, 2};
    fields[1].borrowed = true;
    return descriptor;
}

TEST(IdlCodecTest, DecodesABorrowedFieldWithoutCopyingItsBytes) {
    Buffer encoded;
    DynamicMessage source(&borrowed_string_descriptor());
    source.mutable_field(1)->set_string(std::string("hello"));
    source.mutable_field(2)->set_string(std::string("note-bytes"));
    ASSERT_TRUE(encode_message(source, encoded).has_value());

    const std::string bytes(encoded.view().as_string_view());
    DynamicMessage decoded(&borrowed_string_descriptor());
    ASSERT_TRUE(decode_message(BufferView{std::string_view(bytes)}, decoded).has_value());

    const FieldValue* note = decoded.find_field(2);
    ASSERT_NE(note, nullptr);
    ASSERT_TRUE(note->is_borrowed());
    EXPECT_EQ(note->as_string_view(), "note-bytes");
    // The view names the input, not a copy of it: that is what makes a borrowed field free,
    // and it is also what ends when the input does.
    const char* begin = bytes.data();
    EXPECT_GE(note->as_string_view().data(), begin);
    EXPECT_LE(note->as_string_view().data() + note->as_string_view().size(), begin + bytes.size());

    // An unannotated field keeps its own bytes.
    const FieldValue* text = decoded.find_field(1);
    ASSERT_NE(text, nullptr);
    EXPECT_FALSE(text->is_borrowed());
    EXPECT_EQ(text->as_string(), "hello");

    // Writing the decoded message back out produces the same bytes.
    Buffer again;
    ASSERT_TRUE(encode_message(decoded, again).has_value());
    EXPECT_EQ(again.view().as_string_view(), bytes);

    // Asking for a mutable value materialises the borrowed bytes first.
    decoded.mutable_field(2)->set_string(std::string("replacement"));
    const FieldValue* replaced = decoded.find_field(2);
    ASSERT_NE(replaced, nullptr);
    EXPECT_FALSE(replaced->is_borrowed());
    EXPECT_EQ(replaced->as_string(), "replacement");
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

// ---- merged from tests/idl_codec_edge_test.cpp ----

namespace idl_codec_edge_test {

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
using tinyrpc::idl::detail::encode_message_internal;
using tinyrpc::idl::detail::map_key_equal;
using tinyrpc::idl::detail::read_value;
using tinyrpc::idl::detail::upsert_map_entry;
using tinyrpc::idl::detail::validate_required_internal;

const MessageDescriptor& empty_descriptor() {
    static const MessageDescriptor descriptor{"Empty", nullptr, 0};
    return descriptor;
}

const MessageDescriptor& entry_descriptor() {
    static const FieldDescriptor fields[] = {
        {"key", 1, FieldType::INT32, FieldLabel::OPTIONAL, false, nullptr},
        {"value", 2, FieldType::INT32, FieldLabel::OPTIONAL, false, nullptr},
    };
    static const MessageDescriptor descriptor{"Entry", fields, 2};
    return descriptor;
}

const MessageDescriptor& required_descriptor() {
    static const FieldDescriptor fields[] = {
        {"name", 1, FieldType::STRING, FieldLabel::REQUIRED, false, nullptr},
    };
    static const MessageDescriptor descriptor{"Required", fields, 1};
    return descriptor;
}

// One field named "value" at number 1, of the requested scalar type.
template <FieldType Type, FieldLabel Label = FieldLabel::OPTIONAL, bool Packed = false>
const MessageDescriptor& scalar_descriptor() {
    static const FieldDescriptor fields[] = {{"value", 1, Type, Label, Packed, nullptr}};
    static const MessageDescriptor descriptor{"Scalar", fields, 1};
    return descriptor;
}

const MessageDescriptor& dangling_message_descriptor() {
    static const FieldDescriptor fields[] = {
        {"nested", 1, FieldType::MESSAGE, FieldLabel::OPTIONAL, false, nullptr},
    };
    static const MessageDescriptor descriptor{"DanglingMessage", fields, 1};
    return descriptor;
}

const MessageDescriptor& nested_message_descriptor() {
    static const FieldDescriptor fields[] = {
        {"nested", 1, FieldType::MESSAGE, FieldLabel::OPTIONAL, false, &empty_descriptor()},
    };
    static const MessageDescriptor descriptor{"NestedMessage", fields, 1};
    return descriptor;
}

const MessageDescriptor& nested_required_descriptor() {
    static const FieldDescriptor fields[] = {
        {"nested", 1, FieldType::MESSAGE, FieldLabel::OPTIONAL, false, &required_descriptor()},
    };
    static const MessageDescriptor descriptor{"NestedRequired", fields, 1};
    return descriptor;
}

const MessageDescriptor& repeated_required_descriptor() {
    static const FieldDescriptor fields[] = {
        {"nested", 1, FieldType::MESSAGE, FieldLabel::REPEATED, false, &required_descriptor()},
    };
    static const MessageDescriptor descriptor{"RepeatedRequired", fields, 1};
    return descriptor;
}

const MessageDescriptor& map_descriptor() {
    static const FieldDescriptor fields[] = {
        {"labels", 1, FieldType::MAP, FieldLabel::OPTIONAL, false, &entry_descriptor(), nullptr,
         FieldType::STRING, FieldType::STRING},
    };
    static const MessageDescriptor descriptor{"WithMap", fields, 1};
    return descriptor;
}

const MessageDescriptor& dangling_map_descriptor() {
    static const FieldDescriptor fields[] = {
        {"labels", 1, FieldType::MAP, FieldLabel::OPTIONAL, false, nullptr, nullptr,
         FieldType::STRING, FieldType::STRING},
    };
    static const MessageDescriptor descriptor{"DanglingMap", fields, 1};
    return descriptor;
}

const MessageDescriptor& bad_number_descriptor() {
    static const FieldDescriptor fields[] = {
        {"zero", 0, FieldType::INT32, FieldLabel::OPTIONAL, false, nullptr},
    };
    static const MessageDescriptor descriptor{"BadNumber", fields, 1};
    return descriptor;
}

void put_varint(std::string& out, std::uint64_t value) {
    while (value >= 0x80U) {
        out.push_back(static_cast<char>((value & 0x7FU) | 0x80U));
        value >>= 7U;
    }
    out.push_back(static_cast<char>(value));
}

void put_tag(std::string& out, std::uint32_t number, std::uint32_t wire) {
    put_varint(out, (static_cast<std::uint64_t>(number) << 3U) | wire);
}

BufferView view_of(const std::string& bytes) {
    return BufferView{std::string_view(bytes)};
}

TEST(IdlCodecEdgeTest, RejectsScalarsBeyondTheirRange) {
    {
        Buffer out;
        DynamicMessage message(&scalar_descriptor<FieldType::INT32>());
        message.mutable_field(1)->set_int64(std::int64_t{1} << 31U);
        EXPECT_EQ(encode_message(message, out).error(), ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH);
    }
    {
        Buffer out;
        DynamicMessage message(&scalar_descriptor<FieldType::UINT32>());
        message.mutable_field(1)->set_uint64(std::uint64_t{1} << 32U);
        EXPECT_EQ(encode_message(message, out).error(), ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH);
    }
    {
        Buffer out;
        DynamicMessage message(&scalar_descriptor<FieldType::SINT32>());
        message.mutable_field(1)->set_int64(-(std::int64_t{1} << 31U) - 1);
        EXPECT_EQ(encode_message(message, out).error(), ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH);
    }
    {
        Buffer out;
        DynamicMessage message(&scalar_descriptor<FieldType::FIXED32>());
        message.mutable_field(1)->set_uint64(std::uint64_t{1} << 32U);
        EXPECT_EQ(encode_message(message, out).error(), ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH);
    }
    {
        Buffer out;
        DynamicMessage message(&scalar_descriptor<FieldType::SFIXED32>());
        message.mutable_field(1)->set_int64(std::int64_t{1} << 31U);
        EXPECT_EQ(encode_message(message, out).error(), ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH);
    }
}

TEST(IdlCodecEdgeTest, RejectsAStringBeyondTheFieldLimit) {
    Buffer out;
    DynamicMessage message(&scalar_descriptor<FieldType::STRING>());
    message.mutable_field(1)->set_string(std::string(tinyrpc::MESSAGE_MAX_STRING_BYTES + 1, 'x'));
    EXPECT_EQ(encode_message(message, out).error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(IdlCodecEdgeTest, RejectsAMessageFieldWithoutAPayload) {
    Buffer out;
    DynamicMessage message(&nested_message_descriptor());
    message.mutable_field(1)->set_int64(1);
    EXPECT_EQ(encode_message(message, out).error(), ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH);
}

TEST(IdlCodecEdgeTest, ReportsADescriptorThatCannotBeEncoded) {
    Buffer out;
    DynamicMessage dangling(&dangling_message_descriptor());
    EXPECT_EQ(encode_message(dangling, out).error(), ErrorCode::INVALID_ARGUMENT);

    DynamicMessage numbered(&bad_number_descriptor());
    numbered.mutable_field(0)->set_int64(1);
    EXPECT_EQ(encode_message_internal(numbered, out, 0).error(), ErrorCode::INVALID_ARGUMENT);

    DynamicMessage untyped;
    EXPECT_EQ(encode_message_internal(untyped, out, 0).error(), ErrorCode::INVALID_ARGUMENT);
}

TEST(IdlCodecEdgeTest, EnforcesTheEncodeLimits) {
    Buffer out;
    DynamicMessage message(&empty_descriptor());
    EXPECT_EQ(encode_message_internal(message, out, tinyrpc::MESSAGE_MAX_NESTING_DEPTH + 1).error(),
              ErrorCode::LIMIT_EXCEEDED);
    EXPECT_EQ(validate_required_internal(message, tinyrpc::MESSAGE_MAX_NESTING_DEPTH + 1).error(),
              ErrorCode::LIMIT_EXCEEDED);

    DynamicMessage repeated(&scalar_descriptor<FieldType::INT32, FieldLabel::REPEATED>());
    FieldValue element;
    element.set_int64(1);
    for (std::size_t index = 0; index <= tinyrpc::MESSAGE_MAX_REPEATED_ELEMENTS; ++index) {
        repeated.mutable_field(1)->add_element(element);
    }
    EXPECT_EQ(encode_message_internal(repeated, out, 0).error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(IdlCodecEdgeTest, PropagatesAFailedRepeatedElement) {
    FieldValue narrow;
    narrow.set_int64(std::int64_t{1} << 31U);

    Buffer packed_out;
    DynamicMessage packed(&scalar_descriptor<FieldType::INT32, FieldLabel::REPEATED, true>());
    packed.mutable_field(1)->add_element(narrow);
    EXPECT_EQ(encode_message_internal(packed, packed_out, 0).error(),
              ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH);

    Buffer plain_out;
    DynamicMessage plain(&scalar_descriptor<FieldType::INT32, FieldLabel::REPEATED>());
    plain.mutable_field(1)->add_element(narrow);
    EXPECT_EQ(encode_message_internal(plain, plain_out, 0).error(),
              ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH);
}

TEST(IdlCodecEdgeTest, RejectsAMapEntryWithoutAMessage) {
    Buffer out;
    DynamicMessage message(&map_descriptor());
    message.mutable_field(1)->add_element();
    EXPECT_EQ(encode_message_internal(message, out, 0).error(),
              ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH);
}

TEST(IdlCodecEdgeTest, PropagatesAFailedNestedEncode) {
    Buffer out;
    DynamicMessage singular(&nested_message_descriptor());
    auto nested = std::make_unique<DynamicMessage>(&scalar_descriptor<FieldType::INT32>());
    nested->mutable_field(1)->set_int64(std::int64_t{1} << 31U);
    singular.mutable_field(1)->set_message(std::move(nested));
    EXPECT_EQ(encode_message_internal(singular, out, 0).error(),
              ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH);
}

TEST(IdlCodecEdgeTest, ReportsValidationGaps) {
    {
        DynamicMessage message(&dangling_map_descriptor());
        FieldValue entry;
        entry.set_message(std::make_unique<DynamicMessage>(&entry_descriptor()));
        message.mutable_field(1)->add_element(std::move(entry));
        EXPECT_EQ(validate_required_internal(message, 0).error(), ErrorCode::INVALID_ARGUMENT);
    }
    {
        DynamicMessage message(&dangling_message_descriptor());
        EXPECT_EQ(validate_required_internal(message, 0).error(), ErrorCode::INVALID_ARGUMENT);
    }
    {
        DynamicMessage message(&repeated_required_descriptor());
        message.mutable_field(1)->add_element();
        EXPECT_EQ(validate_required_internal(message, 0).error(),
                  ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH);
    }
    {
        DynamicMessage message(&map_descriptor());
        FieldValue entry;
        entry.set_message(std::make_unique<DynamicMessage>(&required_descriptor()));
        message.mutable_field(1)->add_element(std::move(entry));
        EXPECT_EQ(validate_required_internal(message, 0).error(),
                  ErrorCode::MESSAGE_MISSING_REQUIRED_FIELD);
    }
    {
        DynamicMessage message(&repeated_required_descriptor());
        FieldValue entry;
        entry.set_message(std::make_unique<DynamicMessage>(&required_descriptor()));
        message.mutable_field(1)->add_element(std::move(entry));
        EXPECT_EQ(validate_required_internal(message, 0).error(),
                  ErrorCode::MESSAGE_MISSING_REQUIRED_FIELD);
    }
    {
        DynamicMessage message(&nested_required_descriptor());
        message.mutable_field(1)->set_message(
            std::make_unique<DynamicMessage>(&required_descriptor()));
        EXPECT_EQ(validate_required_internal(message, 0).error(),
                  ErrorCode::MESSAGE_MISSING_REQUIRED_FIELD);
    }
}

TEST(IdlCodecEdgeTest, RejectsMalformedTags) {
    {
        std::string bytes;
        bytes.push_back(static_cast<char>(0x80));
        DynamicMessage message(&empty_descriptor());
        EXPECT_FALSE(decode_message(view_of(bytes), message).has_value());
    }
    {
        std::string bytes;
        put_tag(bytes, 0, 0);
        DynamicMessage message(&empty_descriptor());
        EXPECT_EQ(decode_message(view_of(bytes), message).error(), ErrorCode::MESSAGE_INVALID_TAG);
    }
    {
        std::string bytes;
        put_tag(bytes, 1, 3);
        put_varint(bytes, 1);
        DynamicMessage message(&empty_descriptor());
        // START_GROUP (wire 3) is now a valid group frame; the truncated nested tag (0)
        // is what makes this malformed.
        EXPECT_EQ(decode_message(view_of(bytes), message).error(), ErrorCode::MESSAGE_INVALID_TAG);
    }
}

TEST(IdlCodecEdgeTest, SkipsUnknownFields) {
    {
        std::string bytes;
        put_tag(bytes, 99, 0);
        put_varint(bytes, 7);
        DynamicMessage message(&empty_descriptor());
        EXPECT_TRUE(decode_message(view_of(bytes), message).has_value());
    }
    {
        std::string bytes;
        put_tag(bytes, 99, 1);
        bytes.append(8, 'a');
        DynamicMessage message(&empty_descriptor());
        EXPECT_TRUE(decode_message(view_of(bytes), message).has_value());
    }
    {
        std::string bytes;
        put_tag(bytes, 99, 5);
        bytes.append(4, 'a');
        DynamicMessage message(&empty_descriptor());
        EXPECT_TRUE(decode_message(view_of(bytes), message).has_value());
    }
    {
        std::string bytes;
        put_tag(bytes, 99, 2);
        put_varint(bytes, 2);
        bytes.append("ab");
        DynamicMessage message(&empty_descriptor());
        EXPECT_TRUE(decode_message(view_of(bytes), message).has_value());
    }
}

TEST(IdlCodecEdgeTest, RejectsATruncatedSkippedField) {
    {
        std::string bytes;
        put_tag(bytes, 99, 1);
        bytes.append(3, 'a');
        DynamicMessage message(&empty_descriptor());
        EXPECT_EQ(decode_message(view_of(bytes), message).error(), ErrorCode::TRUNCATED);
    }
    {
        std::string bytes;
        put_tag(bytes, 99, 5);
        bytes.append(2, 'a');
        DynamicMessage message(&empty_descriptor());
        EXPECT_EQ(decode_message(view_of(bytes), message).error(), ErrorCode::TRUNCATED);
    }
    {
        std::string bytes;
        put_tag(bytes, 99, 2);
        put_varint(bytes, 5);
        bytes.append("ab");
        DynamicMessage message(&empty_descriptor());
        EXPECT_FALSE(decode_message(view_of(bytes), message).has_value());
    }
}

TEST(IdlCodecEdgeTest, RejectsADanglingNestedOrMapDescriptor) {
    {
        std::string bytes;
        put_tag(bytes, 1, 2);
        put_varint(bytes, 0);
        DynamicMessage message(&dangling_message_descriptor());
        EXPECT_EQ(decode_message(view_of(bytes), message).error(), ErrorCode::INVALID_ARGUMENT);
    }
    {
        std::string bytes;
        put_tag(bytes, 1, 2);
        put_varint(bytes, 0);
        DynamicMessage message(&dangling_map_descriptor());
        EXPECT_EQ(decode_message(view_of(bytes), message).error(), ErrorCode::INVALID_ARGUMENT);
    }
}

TEST(IdlCodecEdgeTest, RejectsABrokenMapEntry) {
    {
        std::string bytes;
        put_tag(bytes, 1, 2);
        put_varint(bytes, 5);
        bytes.append("a");
        DynamicMessage message(&map_descriptor());
        EXPECT_FALSE(decode_message(view_of(bytes), message).has_value());
    }
    {
        std::string entry;
        put_tag(entry, 0, 0);
        std::string bytes;
        put_tag(bytes, 1, 2);
        put_varint(bytes, entry.size());
        bytes.append(entry);
        DynamicMessage message(&map_descriptor());
        EXPECT_EQ(decode_message(view_of(bytes), message).error(), ErrorCode::MESSAGE_INVALID_TAG);
    }
}

TEST(IdlCodecEdgeTest, RejectsAMapEntryWithoutAKey) {
    const FieldDescriptor& field = map_descriptor().fields[0];
    FieldValue map_value;
    auto keyless = std::make_unique<DynamicMessage>(&bad_number_descriptor());
    EXPECT_EQ(upsert_map_entry(map_value, field, std::move(keyless)).error(),
              ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH);
    EXPECT_EQ(map_value.element_count(), 0U);
}

TEST(IdlCodecEdgeTest, RejectsAMapEntryThatIsNotAMessage) {
    const FieldDescriptor& field = map_descriptor().fields[0];
    FieldValue map_value;
    map_value.add_element();
    auto entry = std::make_unique<DynamicMessage>(&entry_descriptor());
    entry->mutable_field(1)->set_int64(1);
    EXPECT_EQ(upsert_map_entry(map_value, field, std::move(entry)).error(),
              ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH);
}

TEST(IdlCodecEdgeTest, ReplacesAMapEntryWithTheSameKey) {
    const FieldDescriptor& field = map_descriptor().fields[0];
    FieldValue map_value;
    auto first = std::make_unique<DynamicMessage>(&entry_descriptor());
    first->mutable_field(1)->set_int64(1);
    first->mutable_field(2)->set_int64(10);
    ASSERT_TRUE(upsert_map_entry(map_value, field, std::move(first)).has_value());

    auto second = std::make_unique<DynamicMessage>(&entry_descriptor());
    second->mutable_field(1)->set_int64(1);
    second->mutable_field(2)->set_int64(20);
    ASSERT_TRUE(upsert_map_entry(map_value, field, std::move(second)).has_value());
    ASSERT_EQ(map_value.element_count(), 1U);
    EXPECT_EQ(map_value.element(0).message()->field_at(1).as_int64(), 20);
}

TEST(IdlCodecEdgeTest, ComparesMapKeysByTheirType) {
    FieldValue left;
    FieldValue right;
    left.set_bool(true);
    right.set_bool(true);
    EXPECT_TRUE(map_key_equal(left, right, FieldType::BOOL));

    FieldValue wide_left;
    FieldValue wide_right;
    wide_left.set_uint64(7);
    wide_right.set_uint64(7);
    EXPECT_TRUE(map_key_equal(wide_left, wide_right, FieldType::UINT32));
    EXPECT_TRUE(map_key_equal(wide_left, wide_right, FieldType::FIXED64));

    FieldValue text_left;
    FieldValue text_right;
    text_left.set_string("k");
    text_right.set_string("k");
    EXPECT_TRUE(map_key_equal(text_left, text_right, FieldType::STRING));

    FieldValue zero_left;
    FieldValue zero_right;
    EXPECT_FALSE(map_key_equal(zero_left, zero_right, FieldType::DOUBLE));
}

TEST(IdlCodecEdgeTest, RejectsAMismatchedWireType) {
    std::string bytes;
    put_tag(bytes, 1, 1);
    bytes.append(8, 'a');
    DynamicMessage message(&scalar_descriptor<FieldType::INT32>());
    EXPECT_EQ(decode_message(view_of(bytes), message).error(),
              ErrorCode::MESSAGE_WIRE_TYPE_MISMATCH);
}

TEST(IdlCodecEdgeTest, RejectsTruncatedScalars) {
    auto truncated_varint = [](const MessageDescriptor& descriptor) {
        std::string bytes;
        put_tag(bytes, 1, 0);
        bytes.push_back(static_cast<char>(0x80));
        DynamicMessage message(&descriptor);
        return decode_message(view_of(bytes), message).has_value();
    };
    EXPECT_FALSE(truncated_varint(scalar_descriptor<FieldType::INT32>()));
    EXPECT_FALSE(truncated_varint(scalar_descriptor<FieldType::INT64>()));
    EXPECT_FALSE(truncated_varint(scalar_descriptor<FieldType::UINT32>()));
    EXPECT_FALSE(truncated_varint(scalar_descriptor<FieldType::UINT64>()));
    EXPECT_FALSE(truncated_varint(scalar_descriptor<FieldType::SINT32>()));
    EXPECT_FALSE(truncated_varint(scalar_descriptor<FieldType::SINT64>()));

    auto truncated_fixed32 = [](const MessageDescriptor& descriptor) {
        std::string bytes;
        put_tag(bytes, 1, 5);
        bytes.append(2, 'a');
        DynamicMessage message(&descriptor);
        return decode_message(view_of(bytes), message).error();
    };
    EXPECT_EQ(truncated_fixed32(scalar_descriptor<FieldType::FIXED32>()), ErrorCode::TRUNCATED);
    EXPECT_EQ(truncated_fixed32(scalar_descriptor<FieldType::SFIXED32>()), ErrorCode::TRUNCATED);
    EXPECT_EQ(truncated_fixed32(scalar_descriptor<FieldType::FLOAT>()), ErrorCode::TRUNCATED);

    auto truncated_fixed64 = [](const MessageDescriptor& descriptor) {
        std::string bytes;
        put_tag(bytes, 1, 1);
        bytes.append(4, 'a');
        DynamicMessage message(&descriptor);
        return decode_message(view_of(bytes), message).error();
    };
    EXPECT_EQ(truncated_fixed64(scalar_descriptor<FieldType::FIXED64>()), ErrorCode::TRUNCATED);
    EXPECT_EQ(truncated_fixed64(scalar_descriptor<FieldType::SFIXED64>()), ErrorCode::TRUNCATED);
    EXPECT_EQ(truncated_fixed64(scalar_descriptor<FieldType::DOUBLE>()), ErrorCode::TRUNCATED);

    std::string text;
    put_tag(text, 1, 2);
    put_varint(text, 5);
    text.append("a");
    DynamicMessage text_message(&scalar_descriptor<FieldType::STRING>());
    EXPECT_FALSE(decode_message(view_of(text), text_message).has_value());
}

TEST(IdlCodecEdgeTest, RejectsNestedValuesThatCannotBeRead) {
    {
        std::string inner;
        put_tag(inner, 0, 0);
        std::string bytes;
        put_tag(bytes, 1, 2);
        put_varint(bytes, inner.size());
        bytes.append(inner);
        DynamicMessage message(&nested_message_descriptor());
        EXPECT_EQ(decode_message(view_of(bytes), message).error(), ErrorCode::MESSAGE_INVALID_TAG);
    }
    {
        const FieldDescriptor& field = nested_message_descriptor().fields[0];
        std::string bytes;
        put_varint(bytes, 0);
        FieldValue value;
        BufferView input = view_of(bytes);
        EXPECT_EQ(read_value(field, input, value, tinyrpc::MESSAGE_MAX_NESTING_DEPTH).error(),
                  ErrorCode::LIMIT_EXCEEDED);
    }
    {
        const FieldDescriptor& field = dangling_message_descriptor().fields[0];
        std::string bytes;
        put_varint(bytes, 0);
        FieldValue value;
        BufferView input = view_of(bytes);
        EXPECT_EQ(read_value(field, input, value, 0).error(), ErrorCode::INVALID_ARGUMENT);
    }
}

TEST(IdlCodecEdgeTest, EnforcesTheDecodeLimits) {
    {
        std::string packed;
        packed.append(static_cast<std::size_t>(tinyrpc::MESSAGE_MAX_REPEATED_ELEMENTS) + 1, '\x01');
        std::string bytes;
        put_tag(bytes, 1, 2);
        put_varint(bytes, packed.size());
        bytes.append(packed);
        DynamicMessage message(&scalar_descriptor<FieldType::INT32, FieldLabel::REPEATED>());
        EXPECT_EQ(decode_message(view_of(bytes), message).error(), ErrorCode::LIMIT_EXCEEDED);
    }
    {
        std::string bytes;
        for (std::size_t index = 0; index <= tinyrpc::MESSAGE_MAX_REPEATED_ELEMENTS; ++index) {
            put_tag(bytes, 1, 0);
            put_varint(bytes, 1);
        }
        DynamicMessage message(&scalar_descriptor<FieldType::INT32, FieldLabel::REPEATED>());
        EXPECT_EQ(decode_message(view_of(bytes), message).error(), ErrorCode::LIMIT_EXCEEDED);
    }
    {
        std::string packed;
        packed.push_back(static_cast<char>(0x80));
        std::string bytes;
        put_tag(bytes, 1, 2);
        put_varint(bytes, packed.size());
        bytes.append(packed);
        DynamicMessage message(&scalar_descriptor<FieldType::INT32, FieldLabel::REPEATED>());
        EXPECT_FALSE(decode_message(view_of(bytes), message).has_value());
    }
}

}  // namespace idl_codec_edge_test
