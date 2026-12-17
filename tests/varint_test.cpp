#include "tinyrpc/codec/internal/varint.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "tinyrpc/codec/internal/zigzag.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using ::tinyrpc::codec::internal::append_length_prefixed;
using ::tinyrpc::codec::internal::append_sint32;
using ::tinyrpc::codec::internal::append_sint64;
using ::tinyrpc::codec::internal::append_varint;
using ::tinyrpc::codec::internal::decode_length_prefixed;
using ::tinyrpc::codec::internal::decode_sint32;
using ::tinyrpc::codec::internal::decode_sint64;
using ::tinyrpc::codec::internal::decode_varint;
using ::tinyrpc::codec::internal::encode_varint;
using ::tinyrpc::codec::internal::varint_encoded_size;
using ::tinyrpc::codec::internal::zigzag_decode;
using ::tinyrpc::codec::internal::zigzag_encode;

TEST(VarintTest, EncodesBoundaryValues) {
    struct Case {
        std::uint64_t value;
        std::size_t encoded_size;
    };
    const Case cases[] = {
        {0, 1}, {1, 1}, {127, 1}, {128, 2}, {16383, 2}, {16384, 3}, {1ULL << 32, 5}, {~0ULL, 10},
    };

    for (const Case& item : cases) {
        Buffer buffer;
        ::tinyrpc::codec::internal::append_varint(item.value, buffer);
        EXPECT_EQ(buffer.size(), item.encoded_size);
        EXPECT_EQ(::tinyrpc::codec::internal::varint_encoded_size(item.value), item.encoded_size);

        std::uint64_t decoded = 0;
        const auto consumed = ::tinyrpc::codec::internal::decode_varint(buffer.view(), decoded);
        ASSERT_TRUE(consumed.has_value()) << std::string(tinyrpc::to_string(consumed.error()));
        EXPECT_EQ(consumed.value(), item.encoded_size);
        EXPECT_EQ(decoded, item.value);
    }
}

TEST(VarintTest, EncoderRejectsSmallDestination) {
    std::uint8_t one_byte[1] = {};
    EXPECT_EQ(::tinyrpc::codec::internal::encode_varint(300, one_byte, sizeof(one_byte)), 0U);
    EXPECT_EQ(::tinyrpc::codec::internal::encode_varint(1, one_byte, sizeof(one_byte)), 1U);
    EXPECT_EQ(one_byte[0], 1U);

    std::uint8_t ten_bytes[10] = {};
    EXPECT_EQ(::tinyrpc::codec::internal::encode_varint(~0ULL, ten_bytes, sizeof(ten_bytes)), 10U);
}

TEST(VarintTest, RejectsTruncatedInput) {
    const std::uint8_t data[] = {0x80};
    std::uint64_t decoded = 0;
    const auto result =
        ::tinyrpc::codec::internal::decode_varint(BufferView(data, sizeof(data)), decoded);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::TRUNCATED);
}

TEST(VarintTest, RejectsMalformedInput) {
    const std::uint8_t endless[] = {0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80};
    std::uint64_t decoded = 0;
    const auto malformed =
        ::tinyrpc::codec::internal::decode_varint(BufferView(endless, sizeof(endless)), decoded);
    ASSERT_FALSE(malformed.has_value());
    EXPECT_EQ(malformed.error(), ErrorCode::MALFORMED_VARINT);

    const std::uint8_t overflowing[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x02};
    const auto overflow = ::tinyrpc::codec::internal::decode_varint(
        BufferView(overflowing, sizeof(overflowing)), decoded);
    ASSERT_FALSE(overflow.has_value());
    EXPECT_EQ(overflow.error(), ErrorCode::VALUE_OVERFLOW);
}

TEST(VarintTest, ZigZagMapsSignedRange) {
    EXPECT_EQ(::tinyrpc::codec::internal::zigzag_encode(0), 0U);
    EXPECT_EQ(::tinyrpc::codec::internal::zigzag_encode(-1), 1U);
    EXPECT_EQ(::tinyrpc::codec::internal::zigzag_encode(1), 2U);
    EXPECT_EQ(::tinyrpc::codec::internal::zigzag_encode(-2), 3U);
    EXPECT_EQ(::tinyrpc::codec::internal::zigzag_decode(0U), 0);
    EXPECT_EQ(::tinyrpc::codec::internal::zigzag_decode(1U), -1);
    EXPECT_EQ(::tinyrpc::codec::internal::zigzag_decode(2U), 1);
    EXPECT_EQ(::tinyrpc::codec::internal::zigzag_decode(3U), -2);

    const std::int64_t values64[] = {0, -1, 1, std::int64_t{INT64_MIN}, std::int64_t{INT64_MAX}};
    for (const std::int64_t value : values64) {
        EXPECT_EQ(::tinyrpc::codec::internal::zigzag_decode(
                      ::tinyrpc::codec::internal::zigzag_encode(value)),
                  value);
    }

    const std::int32_t values32[] = {0, -1, 1, std::int32_t{INT32_MIN}, std::int32_t{INT32_MAX}};
    for (const std::int32_t value : values32) {
        EXPECT_EQ(::tinyrpc::codec::internal::zigzag_decode(
                      ::tinyrpc::codec::internal::zigzag_encode(value)),
                  value);
    }
}

TEST(VarintTest, SignedValuesRoundTrip) {
    Buffer buffer;
    ::tinyrpc::codec::internal::append_sint32(-300, buffer);
    ::tinyrpc::codec::internal::append_sint64(INT64_MIN, buffer);

    std::int32_t decoded32 = 0;
    const auto consumed32 = ::tinyrpc::codec::internal::decode_sint32(buffer.view(), decoded32);
    ASSERT_TRUE(consumed32.has_value());
    EXPECT_EQ(decoded32, -300);

    std::int64_t decoded64 = 0;
    const auto consumed64 = ::tinyrpc::codec::internal::decode_sint64(
        buffer.view().drop(consumed32.value()), decoded64);
    ASSERT_TRUE(consumed64.has_value());
    EXPECT_EQ(decoded64, INT64_MIN);
}

TEST(VarintTest, LengthPrefixedRoundTrip) {
    Buffer buffer;
    const std::string value = "tinyrpc payload";
    ::tinyrpc::codec::internal::append_length_prefixed(BufferView(std::string_view(value)), buffer);

    BufferView decoded;
    const auto consumed =
        ::tinyrpc::codec::internal::decode_length_prefixed(buffer.view(), 1024, decoded);
    ASSERT_TRUE(consumed.has_value());
    EXPECT_EQ(consumed.value(), buffer.size());
    EXPECT_EQ(decoded.as_string_view(), value);
}

TEST(VarintTest, LengthPrefixHonorsLimit) {
    Buffer buffer;
    ::tinyrpc::codec::internal::append_length_prefixed(BufferView("0123456789"), buffer);

    BufferView decoded;
    const auto limited =
        ::tinyrpc::codec::internal::decode_length_prefixed(buffer.view(), 4, decoded);
    ASSERT_FALSE(limited.has_value());
    EXPECT_EQ(limited.error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(VarintTest, LengthPrefixRejectsTruncatedBody) {
    Buffer buffer;
    ::tinyrpc::codec::internal::append_length_prefixed(BufferView("0123456789"), buffer);

    BufferView decoded;
    const auto truncated = ::tinyrpc::codec::internal::decode_length_prefixed(
        buffer.view().first(buffer.size() - 1), 1024, decoded);
    ASSERT_FALSE(truncated.has_value());
    EXPECT_EQ(truncated.error(), ErrorCode::TRUNCATED);
}

}  // namespace
