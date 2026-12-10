#include "tinyrpc/codec/frame.hpp"

#include <cstdint>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "tinyrpc/codec/endian.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::codec::decode_frame;
using tinyrpc::codec::decode_frame_header;
using tinyrpc::codec::encode_frame;
using tinyrpc::codec::encode_frame_header;
using tinyrpc::codec::FrameHeader;
using tinyrpc::codec::MessageType;
using tinyrpc::codec::RpcStatus;

FrameHeader make_header(MessageType type, std::uint64_t request_id,
                        RpcStatus status = RpcStatus::OK) {
    FrameHeader header;
    header.type = type;
    header.request_id = request_id;
    header.status = status;
    return header;
}

TEST(FrameTest, RoundTripsUnaryRequest) {
    Buffer buffer;
    const auto encoded =
        encode_frame(make_header(MessageType::UNARY_REQUEST, 42), BufferView("demo.Echo"),
                     BufferView("Echo"), BufferView("hello"), buffer);
    ASSERT_TRUE(encoded.has_value()) << std::string(tinyrpc::to_string(encoded.error()));

    const auto decoded = decode_frame(buffer.view());
    ASSERT_TRUE(decoded.has_value()) << std::string(tinyrpc::to_string(decoded.error()));

    const tinyrpc::codec::Frame& frame = decoded.value();
    EXPECT_EQ(frame.header.type, MessageType::UNARY_REQUEST);
    EXPECT_EQ(frame.header.request_id, 42U);
    EXPECT_EQ(frame.header.status, RpcStatus::OK);
    EXPECT_EQ(frame.header.frame_size, buffer.size());
    EXPECT_EQ(frame.service_name.as_string_view(), "demo.Echo");
    EXPECT_EQ(frame.method_name.as_string_view(), "Echo");
    EXPECT_EQ(frame.payload.as_string_view(), "hello");
    EXPECT_EQ(frame.encoded.size(), buffer.size());

    // Payload is a zero copy view into the encoded buffer.
    EXPECT_GE(frame.payload.data(), buffer.data());
    EXPECT_LT(frame.payload.data(), buffer.data() + buffer.size());
}

TEST(FrameTest, RoundTripsUnaryResponseWithStatus) {
    Buffer buffer;
    const auto encoded =
        encode_frame(make_header(MessageType::UNARY_RESPONSE, 7, RpcStatus::SERVICE_NOT_FOUND),
                     BufferView(), BufferView(), BufferView("no such service"), buffer);
    ASSERT_TRUE(encoded.has_value());

    const auto decoded = decode_frame(buffer.view());
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded.value().header.status, RpcStatus::SERVICE_NOT_FOUND);
    EXPECT_TRUE(decoded.value().service_name.empty());
    EXPECT_TRUE(decoded.value().method_name.empty());
    EXPECT_EQ(decoded.value().payload.as_string_view(), "no such service");
}

TEST(FrameTest, AcceptsEmptyPayload) {
    Buffer buffer;
    ASSERT_TRUE(encode_frame(make_header(MessageType::UNARY_REQUEST, 1), BufferView("svc"),
                             BufferView("method"), BufferView(), buffer)
                    .has_value());

    const auto decoded = decode_frame(buffer.view());
    ASSERT_TRUE(decoded.has_value());
    EXPECT_TRUE(decoded.value().payload.empty());
}

TEST(FrameTest, RejectsStreamingFramesWithoutCrashing) {
    std::uint8_t raw[tinyrpc::RPC_FRAME_HEADER_SIZE] = {};
    FrameHeader header = make_header(MessageType::STREAM_START, 9);
    header.frame_size = tinyrpc::RPC_FRAME_HEADER_SIZE;
    encode_frame_header(header, raw);

    const auto decoded = decode_frame(BufferView(raw, sizeof(raw)));
    ASSERT_FALSE(decoded.has_value());
    EXPECT_EQ(decoded.error(), ErrorCode::UNSUPPORTED_FRAME_TYPE);
}

TEST(FrameTest, RejectsEndStreamFlagOnUnaryFrame) {
    Buffer buffer;
    FrameHeader header = make_header(MessageType::UNARY_REQUEST, 11);
    header.flags = static_cast<std::uint8_t>(tinyrpc::codec::FrameFlags::END_STREAM);
    ASSERT_TRUE(encode_frame(header, BufferView("svc"), BufferView("method"), BufferView(), buffer)
                    .has_value());

    const auto decoded = decode_frame(buffer.view());
    ASSERT_FALSE(decoded.has_value());
    EXPECT_EQ(decoded.error(), ErrorCode::UNSUPPORTED_FRAME_TYPE);
}

TEST(FrameTest, RejectsCorruptedHeader) {
    std::uint8_t raw[tinyrpc::RPC_FRAME_HEADER_SIZE] = {};
    FrameHeader header = make_header(MessageType::UNARY_REQUEST, 3);
    header.frame_size = tinyrpc::RPC_FRAME_HEADER_SIZE;
    encode_frame_header(header, raw);

    std::uint8_t corrupted[tinyrpc::RPC_FRAME_HEADER_SIZE] = {};
    for (std::size_t index = 0; index < sizeof(raw); ++index) {
        corrupted[index] = raw[index];
    }

    const auto header_error = [](BufferView input) {
        const auto result = decode_frame_header(input);
        return result.has_value() ? ErrorCode::OK : result.error();
    };

    corrupted[0] = static_cast<std::uint8_t>(corrupted[0] ^ 0xFFU);
    EXPECT_EQ(header_error(BufferView(corrupted, sizeof(corrupted))), ErrorCode::MALFORMED_FRAME);

    corrupted[0] = raw[0];
    corrupted[2] = 2;
    EXPECT_EQ(header_error(BufferView(corrupted, sizeof(corrupted))),
              ErrorCode::UNSUPPORTED_VERSION);

    corrupted[2] = tinyrpc::RPC_FRAME_VERSION;
    tinyrpc::codec::store_u16_le(corrupted + 6, 1);
    EXPECT_EQ(header_error(BufferView(corrupted, sizeof(corrupted))), ErrorCode::MALFORMED_FRAME);

    tinyrpc::codec::store_u16_le(corrupted + 6, 0);
    tinyrpc::codec::store_u32_le(corrupted + 16, 10);
    EXPECT_EQ(header_error(BufferView(corrupted, sizeof(corrupted))), ErrorCode::MALFORMED_FRAME);

    tinyrpc::codec::store_u32_le(corrupted + 16,
                                 static_cast<std::uint32_t>(tinyrpc::RPC_FRAME_MAX_TOTAL_SIZE + 1));
    EXPECT_EQ(header_error(BufferView(corrupted, sizeof(corrupted))), ErrorCode::LIMIT_EXCEEDED);
}

TEST(FrameTest, RejectsTruncatedFrame) {
    Buffer buffer;
    const std::string payload(100, 'p');
    ASSERT_TRUE(encode_frame(make_header(MessageType::UNARY_REQUEST, 5), BufferView("svc"),
                             BufferView("method"), BufferView(std::string_view(payload)), buffer)
                    .has_value());

    const auto decoded = decode_frame(buffer.view().first(buffer.size() - 1));
    ASSERT_FALSE(decoded.has_value());
    EXPECT_EQ(decoded.error(), ErrorCode::TRUNCATED);
}

TEST(FrameTest, RejectsOversizedNames) {
    Buffer buffer;
    const std::string service(tinyrpc::RPC_MAX_SERVICE_NAME_LENGTH + 1, 's');
    const auto result = encode_frame(make_header(MessageType::UNARY_REQUEST, 1),
                                     BufferView(std::string_view(service)), BufferView("method"),
                                     BufferView(), buffer);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::LIMIT_EXCEEDED);
    EXPECT_TRUE(buffer.empty());

    const std::string method(tinyrpc::RPC_MAX_METHOD_NAME_LENGTH + 1, 'm');
    const auto method_result =
        encode_frame(make_header(MessageType::UNARY_REQUEST, 1), BufferView("svc"),
                     BufferView(std::string_view(method)), BufferView(), buffer);
    ASSERT_FALSE(method_result.has_value());
    EXPECT_EQ(method_result.error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(FrameTest, RejectsOversizedFrameBeforeWriting) {
    Buffer buffer;
    const std::string payload(tinyrpc::RPC_FRAME_MAX_TOTAL_SIZE, 'p');
    const auto result =
        encode_frame(make_header(MessageType::UNARY_REQUEST, 2), BufferView("svc"),
                     BufferView("method"), BufferView(std::string_view(payload)), buffer);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::LIMIT_EXCEEDED);
    EXPECT_TRUE(buffer.empty());
}

TEST(FrameTest, RejectsEmptyRequestNames) {
    Buffer buffer;
    const auto empty_service =
        encode_frame(make_header(MessageType::UNARY_REQUEST, 1), BufferView(), BufferView("method"),
                     BufferView(), buffer);
    ASSERT_FALSE(empty_service.has_value());
    EXPECT_EQ(empty_service.error(), ErrorCode::INVALID_ARGUMENT);

    const auto empty_method = encode_frame(make_header(MessageType::UNARY_REQUEST, 1),
                                           BufferView("svc"), BufferView(), BufferView(), buffer);
    ASSERT_FALSE(empty_method.has_value());
    EXPECT_EQ(empty_method.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST(FrameTest, RejectsReservedFlagsOnEncode) {
    Buffer buffer;
    FrameHeader header = make_header(MessageType::UNARY_REQUEST, 3);
    header.flags = 0x02;
    const auto result =
        encode_frame(header, BufferView("svc"), BufferView("method"), BufferView(), buffer);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST(FrameTest, RoundTripsVersionRange) {
    const tinyrpc::codec::ProtocolVersionRange range{1, 3};
    std::uint8_t payload[tinyrpc::RPC_PING_PAYLOAD_SIZE];
    tinyrpc::codec::encode_version_range(range, payload);

    const auto decoded = tinyrpc::codec::decode_version_range(BufferView(payload, sizeof(payload)));
    ASSERT_TRUE(decoded.has_value()) << std::string(tinyrpc::to_string(decoded.error()));
    EXPECT_EQ(decoded->min, 1U);
    EXPECT_EQ(decoded->max, 3U);

    // The wire form is little endian: 01 00 03 00.
    EXPECT_EQ(payload[0], 1U);
    EXPECT_EQ(payload[1], 0U);
    EXPECT_EQ(payload[2], 3U);
    EXPECT_EQ(payload[3], 0U);
}

TEST(FrameTest, RejectsMalformedVersionRange) {
    const std::uint8_t short_payload[2] = {1, 0};
    const auto too_short = tinyrpc::codec::decode_version_range(BufferView(short_payload, 2));
    ASSERT_FALSE(too_short.has_value());
    EXPECT_EQ(too_short.error(), ErrorCode::MALFORMED_FRAME);

    // Zero is not a version, and an inverted range describes nothing.
    std::uint8_t zero_min[tinyrpc::RPC_PING_PAYLOAD_SIZE];
    tinyrpc::codec::encode_version_range({0, 1}, zero_min);
    const auto zero = tinyrpc::codec::decode_version_range(BufferView(zero_min, sizeof(zero_min)));
    ASSERT_FALSE(zero.has_value());
    EXPECT_EQ(zero.error(), ErrorCode::MALFORMED_FRAME);

    std::uint8_t inverted[tinyrpc::RPC_PING_PAYLOAD_SIZE];
    tinyrpc::codec::encode_version_range({3, 2}, inverted);
    const auto upside_down =
        tinyrpc::codec::decode_version_range(BufferView(inverted, sizeof(inverted)));
    ASSERT_FALSE(upside_down.has_value());
    EXPECT_EQ(upside_down.error(), ErrorCode::MALFORMED_FRAME);
}

TEST(FrameTest, NegotiatesTheTopOfTheOverlap) {
    using tinyrpc::codec::negotiated_version;
    using tinyrpc::codec::ProtocolVersionRange;
    using tinyrpc::codec::ranges_overlap;

    EXPECT_TRUE(ranges_overlap(ProtocolVersionRange{1, 3}, ProtocolVersionRange{2, 4}));
    EXPECT_TRUE(ranges_overlap(ProtocolVersionRange{1, 1}, ProtocolVersionRange{1, 2}));
    EXPECT_FALSE(ranges_overlap(ProtocolVersionRange{2, 3}, ProtocolVersionRange{1, 1}));

    EXPECT_EQ(negotiated_version(ProtocolVersionRange{1, 3}, ProtocolVersionRange{2, 4}), 3U);
    EXPECT_EQ(negotiated_version(ProtocolVersionRange{1, 1}, ProtocolVersionRange{1, 2}), 1U);
}

TEST(FrameTest, RoundTripsPingFrame) {
    std::uint8_t payload[tinyrpc::RPC_PING_PAYLOAD_SIZE];
    tinyrpc::codec::encode_version_range({1, 1}, payload);

    Buffer buffer;
    const auto encoded = encode_frame(make_header(MessageType::PING, 9), BufferView(), BufferView(),
                                      BufferView(payload, sizeof(payload)), buffer);
    ASSERT_TRUE(encoded.has_value()) << std::string(tinyrpc::to_string(encoded.error()));

    const auto decoded = decode_frame(buffer.view());
    ASSERT_TRUE(decoded.has_value()) << std::string(tinyrpc::to_string(decoded.error()));
    EXPECT_EQ(decoded->header.type, MessageType::PING);
    EXPECT_EQ(decoded->header.request_id, 9U);
    EXPECT_TRUE(decoded->service_name.empty());
    EXPECT_TRUE(decoded->method_name.empty());
    EXPECT_EQ(decoded->payload.size(), tinyrpc::RPC_PING_PAYLOAD_SIZE);
}

TEST(FrameTest, RejectsPingWithRoutingOrWrongPayload) {
    std::uint8_t payload[tinyrpc::RPC_PING_PAYLOAD_SIZE];
    tinyrpc::codec::encode_version_range({1, 1}, payload);

    Buffer buffer;
    const auto with_service =
        encode_frame(make_header(MessageType::PING, 1), BufferView("svc"), BufferView(),
                     BufferView(payload, sizeof(payload)), buffer);
    ASSERT_FALSE(with_service.has_value());
    EXPECT_EQ(with_service.error(), ErrorCode::INVALID_ARGUMENT);

    const auto with_method =
        encode_frame(make_header(MessageType::PING, 1), BufferView(), BufferView("method"),
                     BufferView(payload, sizeof(payload)), buffer);
    ASSERT_FALSE(with_method.has_value());
    EXPECT_EQ(with_method.error(), ErrorCode::INVALID_ARGUMENT);

    const auto short_payload = encode_frame(make_header(MessageType::PING, 1), BufferView(),
                                            BufferView(), BufferView(payload, 3), buffer);
    ASSERT_FALSE(short_payload.has_value());
    EXPECT_EQ(short_payload.error(), ErrorCode::INVALID_ARGUMENT);
}

}  // namespace
