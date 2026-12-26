#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// The wire contract, stated as a test an external implementation can hold itself to.
//
// This target deliberately includes nothing but the public headers: no source, no test
// helper, no internal path. What it asserts is therefore what a peer that only installed
// the package can see, which is the point — a contract that needs a private header to
// check is not a contract. The shapes here are byte level on purpose: two peers agree
// on bytes, not on types, and every number below is a literal so that a constant moving
// without the wire moving is caught rather than followed.
//
// Registered as its own executable (tinyrpc_conformance), so it runs under every test
// mode without widening the unit test binary.
namespace conformance_test {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::MutableBufferView;
using tinyrpc::RPC_FRAME_HEADER_SIZE;
using tinyrpc::codec::decode_frame;
using tinyrpc::codec::decode_frame_header;
using tinyrpc::codec::decode_negotiation;
using tinyrpc::codec::decode_window_update;
using tinyrpc::codec::encode_frame;
using tinyrpc::codec::encode_frame_header;
using tinyrpc::codec::encode_negotiation;
using tinyrpc::codec::encode_window_update;
using tinyrpc::codec::frame_total_size;
using tinyrpc::codec::FrameHeader;
using tinyrpc::codec::is_known_message_type;
using tinyrpc::codec::is_known_rpc_status;
using tinyrpc::codec::MessageType;
using tinyrpc::codec::Negotiation;
using tinyrpc::codec::ProtocolVersionRange;
using tinyrpc::codec::RpcStatus;
using tinyrpc::codec::seal_frame;

// A frame the encoder refuses to write, assembled by hand: the bytes themselves are the
// contract, so the test builds them instead of asking the encoder to. Every size used
// here fits in one varint byte, which is the layout these small strings take.
std::vector<std::uint8_t> hand_built(const FrameHeader& header, std::string_view service = {},
                                     std::string_view method = {},
                                     BufferView payload = BufferView{}) {
    std::vector<std::uint8_t> bytes(frame_total_size(service.size(), method.size(), payload.size()),
                                    0);
    FrameHeader announced = header;
    announced.frame_size = static_cast<std::uint32_t>(bytes.size());
    encode_frame_header(announced, bytes.data());
    std::size_t offset = RPC_FRAME_HEADER_SIZE;
    bytes[offset++] = static_cast<std::uint8_t>(service.size());
    std::copy(service.begin(), service.end(), bytes.begin() + static_cast<std::ptrdiff_t>(offset));
    offset += service.size();
    bytes[offset++] = static_cast<std::uint8_t>(method.size());
    std::copy(method.begin(), method.end(), bytes.begin() + static_cast<std::ptrdiff_t>(offset));
    offset += method.size();
    std::copy(payload.data(), payload.data() + payload.size(),
              bytes.begin() + static_cast<std::ptrdiff_t>(offset));
    // The checksum is the last thing a real sender writes, once the body is in place.
    EXPECT_TRUE(seal_frame(MutableBufferView(bytes.data(), bytes.size())).has_value());
    return bytes;
}

FrameHeader header_of(MessageType type, std::uint64_t request_id, std::uint8_t flags = 0,
                      RpcStatus status = RpcStatus::OK) {
    FrameHeader header;
    header.type = type;
    header.flags = flags;
    header.status = status;
    header.request_id = request_id;
    return header;
}

// Encodes what a well behaved sender would send and decodes it back: the shapes that
// travel every day, checked as bytes rather than as types.
void expect_round_trip(const FrameHeader& header, std::string_view service, std::string_view method,
                       BufferView payload) {
    Buffer encoded;
    ASSERT_TRUE(encode_frame(header, BufferView(service.data(), service.size()),
                             BufferView(method.data(), method.size()), payload, encoded)
                    .has_value());
    const auto decoded = decode_frame(encoded.view());
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->header.type, header.type);
    EXPECT_EQ(decoded->header.request_id, header.request_id);
    EXPECT_EQ(decoded->header.status, header.status);
    EXPECT_EQ(decoded->service_name.as_string_view(), service);
    EXPECT_EQ(decoded->method_name.as_string_view(), method);
    EXPECT_EQ(decoded->payload.as_string_view(), payload.as_string_view());
}

TEST(ConformanceTest, HeaderIsTheVersionOneLayout) {
    FrameHeader header;
    header.type = MessageType::STREAM_WINDOW_UPDATE;
    header.flags = 0x02;
    header.status = RpcStatus::DEADLINE_EXCEEDED;
    header.request_id = 0x0102030405060708ULL;
    header.frame_size = 0x11223344U;

    std::array<std::uint8_t, tinyrpc::RPC_FRAME_HEADER_PREFIX_SIZE> bytes{};
    encode_frame_header(header, bytes.data());

    // Magic is 0x5452 written little endian, so it reads as "RT" in a hex dump.
    EXPECT_EQ(bytes[0], 0x52U);
    EXPECT_EQ(bytes[1], 0x54U);
    EXPECT_EQ(bytes[2], 1U);
    EXPECT_EQ(bytes[3], 8U);
    EXPECT_EQ(bytes[4], 0x02U);
    EXPECT_EQ(bytes[5], 4U);
    EXPECT_EQ(bytes[6], 0U);
    EXPECT_EQ(bytes[7], 0U);

    EXPECT_EQ(bytes[8], 0x08U);
    EXPECT_EQ(bytes[9], 0x07U);
    EXPECT_EQ(bytes[10], 0x06U);
    EXPECT_EQ(bytes[11], 0x05U);
    EXPECT_EQ(bytes[12], 0x04U);
    EXPECT_EQ(bytes[13], 0x03U);
    EXPECT_EQ(bytes[14], 0x02U);
    EXPECT_EQ(bytes[15], 0x01U);

    EXPECT_EQ(bytes[16], 0x44U);
    EXPECT_EQ(bytes[17], 0x33U);
    EXPECT_EQ(bytes[18], 0x22U);
    EXPECT_EQ(bytes[19], 0x11U);
}

TEST(ConformanceTest, MessageTypesAndStatusesAreTheNumbersOnTheWire) {
    EXPECT_EQ(static_cast<int>(MessageType::UNARY_REQUEST), 1);
    EXPECT_EQ(static_cast<int>(MessageType::UNARY_RESPONSE), 2);
    EXPECT_EQ(static_cast<int>(MessageType::STREAM_START), 3);
    EXPECT_EQ(static_cast<int>(MessageType::STREAM_MESSAGE), 4);
    EXPECT_EQ(static_cast<int>(MessageType::STREAM_END), 5);
    EXPECT_EQ(static_cast<int>(MessageType::STREAM_CANCEL), 6);
    EXPECT_EQ(static_cast<int>(MessageType::PING), 7);
    EXPECT_EQ(static_cast<int>(MessageType::STREAM_WINDOW_UPDATE), 8);

    for (std::uint8_t raw = 1; raw <= 8; ++raw) {
        EXPECT_TRUE(is_known_message_type(raw)) << static_cast<int>(raw);
    }
    EXPECT_FALSE(is_known_message_type(0));
    EXPECT_FALSE(is_known_message_type(9));
    EXPECT_FALSE(is_known_message_type(255));

    EXPECT_EQ(static_cast<int>(RpcStatus::OK), 0);
    EXPECT_EQ(static_cast<int>(RpcStatus::INVALID_REQUEST), 1);
    EXPECT_EQ(static_cast<int>(RpcStatus::SERVICE_NOT_FOUND), 2);
    EXPECT_EQ(static_cast<int>(RpcStatus::METHOD_NOT_FOUND), 3);
    EXPECT_EQ(static_cast<int>(RpcStatus::DEADLINE_EXCEEDED), 4);
    EXPECT_EQ(static_cast<int>(RpcStatus::OVERLOADED), 5);
    EXPECT_EQ(static_cast<int>(RpcStatus::INTERNAL_ERROR), 6);
    EXPECT_EQ(static_cast<int>(RpcStatus::NOT_SUPPORTED), 7);
    EXPECT_EQ(static_cast<int>(RpcStatus::CANCELLED), 8);
    EXPECT_EQ(static_cast<int>(RpcStatus::UNAUTHENTICATED), 9);
    EXPECT_EQ(static_cast<int>(RpcStatus::PERMISSION_DENIED), 10);
    EXPECT_EQ(static_cast<int>(RpcStatus::RESOURCE_EXHAUSTED), 11);

    EXPECT_TRUE(is_known_rpc_status(0));
    EXPECT_TRUE(is_known_rpc_status(11));
    EXPECT_FALSE(is_known_rpc_status(12));
}

TEST(ConformanceTest, FrameSizeIsTheSumOfItsParts) {
    // 24 header + (1 + 5) service + (1 + 4) method + 3 payload.
    EXPECT_EQ(frame_total_size(5, 4, 3), 24U + 1U + 5U + 1U + 4U + 3U);
    // A 130 byte name takes a two byte varint, and that has to be counted too.
    EXPECT_EQ(frame_total_size(0, 130, 4, 3), 24U + 2U + 130U + 1U + 4U + 3U);
    // A metadata block is behind its own varint length: 1 + 58 here.
    EXPECT_EQ(frame_total_size(58, 4, 4, 0), 24U + 1U + 58U + 1U + 4U + 1U + 4U + 0U);
}

TEST(ConformanceTest, EveryTypeSurvivesEncodeAndDecode) {
    expect_round_trip(header_of(MessageType::UNARY_REQUEST, 11), "Echo", "call",
                      BufferView("hi", 2));
    expect_round_trip(header_of(MessageType::STREAM_START, 12), "Chat", "Chat", BufferView{});
    expect_round_trip(header_of(MessageType::STREAM_MESSAGE, 12), {}, {}, BufferView("hi", 2));
    expect_round_trip(header_of(MessageType::STREAM_END, 12, 0, RpcStatus::CANCELLED), {}, {},
                      BufferView{});
    expect_round_trip(header_of(MessageType::STREAM_CANCEL, 13), {}, {}, BufferView{});
    expect_round_trip(header_of(MessageType::UNARY_RESPONSE, 11, 0, RpcStatus::SERVICE_NOT_FOUND),
                      {}, {}, BufferView{});

    // PING carries the eight byte negotiation, and nothing else.
    Negotiation negotiation;
    negotiation.range = ProtocolVersionRange{1, 1};
    negotiation.features = tinyrpc::RPC_FEATURE_STREAM_WINDOW;
    std::array<std::uint8_t, tinyrpc::RPC_PING_PAYLOAD_SIZE> ping{};
    encode_negotiation(negotiation, ping.data());
    expect_round_trip(header_of(MessageType::PING, 14), {}, {},
                      BufferView(ping.data(), ping.size()));

    // Credit is the four byte body of its own frame type.
    std::array<std::uint8_t, tinyrpc::RPC_STREAM_WINDOW_UPDATE_PAYLOAD_SIZE> credit{};
    encode_window_update(1024, credit.data());
    expect_round_trip(header_of(MessageType::STREAM_WINDOW_UPDATE, 12), {}, {},
                      BufferView(credit.data(), credit.size()));
}

TEST(ConformanceTest, RefusesTheShapesTheVersionCannotCarry) {
    // A type past the last one this version defines.
    {
        FrameHeader header = header_of(MessageType::STREAM_MESSAGE, 21);
        header.type = static_cast<MessageType>(9);
        const auto bytes = hand_built(header, {}, {}, BufferView("x", 1));
        EXPECT_EQ(decode_frame(BufferView(bytes.data(), bytes.size())).error(),
                  ErrorCode::MALFORMED_FRAME);
    }
    // A reserved flag bit: an error, not a silently ignored field.
    {
        FrameHeader header = header_of(MessageType::STREAM_MESSAGE, 22, 0x08);
        const auto bytes = hand_built(header, {}, {}, BufferView("x", 1));
        EXPECT_EQ(decode_frame(BufferView(bytes.data(), bytes.size())).error(),
                  ErrorCode::MALFORMED_FRAME);
    }
    // END_STREAM is the second, weaker spelling of STREAM_END, so it stays refused.
    {
        FrameHeader header = header_of(MessageType::STREAM_MESSAGE, 23, 0x01);
        const auto bytes = hand_built(header, {}, {}, BufferView("x", 1));
        EXPECT_EQ(decode_frame(BufferView(bytes.data(), bytes.size())).error(),
                  ErrorCode::UNSUPPORTED_FRAME_TYPE);
    }
    // A PING is answered before anything is dispatched, so it routes nowhere.
    {
        FrameHeader header = header_of(MessageType::PING, 24);
        const auto bytes = hand_built(header, "Echo", {}, BufferView{});
        EXPECT_EQ(decode_frame(BufferView(bytes.data(), bytes.size())).error(),
                  ErrorCode::MALFORMED_FRAME);
    }
    // Credit is exactly four bytes; a fifth byte is not a number this side can read.
    {
        FrameHeader header = header_of(MessageType::STREAM_WINDOW_UPDATE, 25);
        const auto bytes = hand_built(header, {}, {}, BufferView("\x01\x00\x00\x00\x00", 5));
        EXPECT_EQ(decode_frame(BufferView(bytes.data(), bytes.size())).error(),
                  ErrorCode::MALFORMED_FRAME);
    }
    // END is a state change; a payload on it is a message that arrived too late.
    {
        FrameHeader header = header_of(MessageType::STREAM_END, 26);
        const auto bytes = hand_built(header, {}, {}, BufferView("late", 4));
        EXPECT_EQ(decode_frame(BufferView(bytes.data(), bytes.size())).error(),
                  ErrorCode::MALFORMED_FRAME);
    }
    // A stream message names its stream by id and nothing else.
    {
        FrameHeader header = header_of(MessageType::STREAM_MESSAGE, 27);
        const auto bytes = hand_built(header, "Chat", "Chat", BufferView{});
        EXPECT_EQ(decode_frame(BufferView(bytes.data(), bytes.size())).error(),
                  ErrorCode::MALFORMED_FRAME);
    }
    // A header cut in half is where the read path resynchronizes.
    {
        FrameHeader header = header_of(MessageType::STREAM_MESSAGE, 28);
        const auto bytes = hand_built(header, {}, {}, BufferView("x", 1));
        const BufferView cut(bytes.data(), 10);
        EXPECT_EQ(decode_frame_header(cut).error(), ErrorCode::TRUNCATED);
    }
    // More bytes announced than the buffer holds.
    {
        FrameHeader header = header_of(MessageType::STREAM_MESSAGE, 29);
        header.frame_size = 64;
        std::vector<std::uint8_t> bytes(22, 0);
        encode_frame_header(header, bytes.data());
        bytes[20] = 0;
        bytes[21] = 0;
        EXPECT_EQ(decode_frame(BufferView(bytes.data(), bytes.size())).error(),
                  ErrorCode::TRUNCATED);
    }
    // A service name past RPC_MAX_SERVICE_NAME_LENGTH (128).
    {
        FrameHeader header = header_of(MessageType::UNARY_REQUEST, 30);
        const auto bytes = hand_built(header, std::string(200, 'S'), "call", BufferView{});
        EXPECT_FALSE(decode_frame(BufferView(bytes.data(), bytes.size())).has_value());
    }
}

TEST(ConformanceTest, WindowCreditIsFourLittleEndianBytes) {
    std::array<std::uint8_t, 4> bytes{};
    encode_window_update(0x01020304U, bytes.data());
    EXPECT_EQ(bytes[0], 0x04U);
    EXPECT_EQ(bytes[1], 0x03U);
    EXPECT_EQ(bytes[2], 0x02U);
    EXPECT_EQ(bytes[3], 0x01U);
    EXPECT_EQ(decode_window_update(BufferView(bytes.data(), bytes.size())), 0x01020304U);
}

TEST(ConformanceTest, NegotiationCarriesARangeAndFeatureBits) {
    Negotiation negotiation;
    negotiation.range = ProtocolVersionRange{1, 2};
    negotiation.features = tinyrpc::RPC_FEATURE_STREAM_WINDOW;

    std::array<std::uint8_t, tinyrpc::RPC_PING_PAYLOAD_SIZE> payload{};
    encode_negotiation(negotiation, payload.data());
    EXPECT_EQ(payload[0], 1U);
    EXPECT_EQ(payload[1], 0U);
    EXPECT_EQ(payload[2], 2U);
    EXPECT_EQ(payload[3], 0U);
    EXPECT_EQ(payload[4], 0x08U);
    EXPECT_EQ(payload[5], 0U);
    EXPECT_EQ(payload[6], 0U);
    EXPECT_EQ(payload[7], 0U);

    const auto decoded = decode_negotiation(BufferView(payload.data(), payload.size()));
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->range.min, 1);
    EXPECT_EQ(decoded->range.max, 2);
    EXPECT_EQ(decoded->features, tinyrpc::RPC_FEATURE_STREAM_WINDOW);

    // The four byte form is what a peer that predates features sends, and it reads as
    // "no features" rather than as a malformed payload.
    std::array<std::uint8_t, tinyrpc::RPC_PING_LEGACY_PAYLOAD_SIZE> legacy{1, 0, 2, 0};
    const auto short_form = decode_negotiation(BufferView(legacy.data(), legacy.size()));
    ASSERT_TRUE(short_form.has_value());
    EXPECT_EQ(short_form->range.min, 1);
    EXPECT_EQ(short_form->range.max, 2);
    EXPECT_EQ(short_form->features, 0U);
}

TEST(ConformanceTest, ConstantsAnExternalPeerHasToAgreeOn) {
    EXPECT_EQ(tinyrpc::RPC_FRAME_MAGIC, 0x5452U);
    EXPECT_EQ(tinyrpc::RPC_FRAME_VERSION, 1U);
    EXPECT_EQ(tinyrpc::RPC_FRAME_HEADER_SIZE, 24U);
    EXPECT_EQ(tinyrpc::RPC_PROTOCOL_VERSION_MIN, 1U);
    EXPECT_EQ(tinyrpc::RPC_PROTOCOL_VERSION_MAX, 1U);
    EXPECT_EQ(tinyrpc::RPC_PING_PAYLOAD_SIZE, 8U);
    EXPECT_EQ(tinyrpc::RPC_PING_LEGACY_PAYLOAD_SIZE, 4U);
    EXPECT_EQ(tinyrpc::RPC_METADATA_MAX_SIZE, 1024U);
    EXPECT_EQ(tinyrpc::RPC_MAX_SERVICE_NAME_LENGTH, 128U);
    EXPECT_EQ(tinyrpc::RPC_MAX_METHOD_NAME_LENGTH, 128U);
    EXPECT_EQ(tinyrpc::RPC_STREAM_WINDOW_UPDATE_PAYLOAD_SIZE, 4U);
    EXPECT_EQ(tinyrpc::RPC_STREAM_WINDOW_BYTES, 256U * 1024U);
    EXPECT_EQ(tinyrpc::RPC_COMPRESSION_MIN_PAYLOAD_SIZE, 512U);
    EXPECT_EQ(tinyrpc::RPC_TRACE_ID_SIZE, 16U);
    EXPECT_EQ(tinyrpc::codec::RPC_METADATA_IDEMPOTENCY_KEY_SIZE, 16U);

    // One bit per feature, so a profile is a bitmask rather than a number with an order.
    EXPECT_EQ(tinyrpc::RPC_FEATURE_ZSTD_COMPRESSION, 0x0000'0001U);
    EXPECT_EQ(tinyrpc::RPC_FEATURE_GZIP_COMPRESSION, 0x0000'0002U);
    EXPECT_EQ(tinyrpc::RPC_FEATURE_LZ4_COMPRESSION, 0x0000'0004U);
    EXPECT_EQ(tinyrpc::RPC_FEATURE_STREAM_WINDOW, 0x0000'0008U);
    EXPECT_EQ(tinyrpc::RPC_FEATURE_ZSTD_COMPRESSION | tinyrpc::RPC_FEATURE_GZIP_COMPRESSION |
                  tinyrpc::RPC_FEATURE_LZ4_COMPRESSION | tinyrpc::RPC_FEATURE_STREAM_WINDOW,
              0x0000'000FU);
}

}  // namespace conformance_test
