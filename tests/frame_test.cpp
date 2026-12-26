#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/codec/internal/endian.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

#include <gtest/gtest.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::codec::child_metadata;
using tinyrpc::codec::decode_frame;
using tinyrpc::codec::decode_frame_header;
using tinyrpc::codec::decode_metadata;
using tinyrpc::codec::encode_frame;
using tinyrpc::codec::encode_frame_header;
using tinyrpc::codec::frame_total_size;
using tinyrpc::codec::FrameFlags;
using tinyrpc::codec::FrameHeader;
using tinyrpc::codec::FrameMetadata;
using tinyrpc::codec::MessageType;
using tinyrpc::codec::RpcStatus;
using tinyrpc::codec::trace_log_fields;
using tinyrpc::codec::TraceId;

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

TEST(FrameTest, DecodesAStreamStartWithItsRouting) {
    Buffer buffer;
    FrameHeader header = make_header(MessageType::STREAM_START, 9);
    ASSERT_TRUE(
        encode_frame(header, BufferView("svc"), BufferView("method"), BufferView("first"), buffer)
            .has_value());

    const auto decoded = decode_frame(buffer.view());
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->service_name.as_string_view(), "svc");
    EXPECT_EQ(decoded->method_name.as_string_view(), "method");
    EXPECT_EQ(decoded->payload.as_string_view(), "first");
}

TEST(FrameTest, DecodesAStreamMessageAndEndWithoutRouting) {
    Buffer message;
    FrameHeader message_header = make_header(MessageType::STREAM_MESSAGE, 14);
    ASSERT_TRUE(
        encode_frame(message_header, BufferView(), BufferView(), BufferView("chunk"), message)
            .has_value());
    const auto decoded_message = decode_frame(message.view());
    ASSERT_TRUE(decoded_message.has_value());
    EXPECT_EQ(decoded_message->payload.as_string_view(), "chunk");

    Buffer end;
    FrameHeader end_header = make_header(MessageType::STREAM_END, 14);
    end_header.status = RpcStatus::OK;
    ASSERT_TRUE(
        encode_frame(end_header, BufferView(), BufferView(), BufferView(), end).has_value());
    const auto decoded_end = decode_frame(end.view());
    ASSERT_TRUE(decoded_end.has_value());
    EXPECT_EQ(decoded_end->header.status, RpcStatus::OK);
    EXPECT_EQ(decoded_end->payload.size(), 0U);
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
    ::tinyrpc::codec::internal::store_u16_le(corrupted + 6, 1);
    EXPECT_EQ(header_error(BufferView(corrupted, sizeof(corrupted))), ErrorCode::MALFORMED_FRAME);

    ::tinyrpc::codec::internal::store_u16_le(corrupted + 6, 0);
    ::tinyrpc::codec::internal::store_u32_le(corrupted + 16, 10);
    EXPECT_EQ(header_error(BufferView(corrupted, sizeof(corrupted))), ErrorCode::MALFORMED_FRAME);

    ::tinyrpc::codec::internal::store_u32_le(
        corrupted + 16, static_cast<std::uint32_t>(tinyrpc::RPC_FRAME_MAX_TOTAL_SIZE + 1));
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
    std::uint8_t payload[tinyrpc::RPC_PING_LEGACY_PAYLOAD_SIZE];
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
    std::uint8_t zero_min[tinyrpc::RPC_PING_LEGACY_PAYLOAD_SIZE];
    tinyrpc::codec::encode_version_range({0, 1}, zero_min);
    const auto zero = tinyrpc::codec::decode_version_range(BufferView(zero_min, sizeof(zero_min)));
    ASSERT_FALSE(zero.has_value());
    EXPECT_EQ(zero.error(), ErrorCode::MALFORMED_FRAME);

    std::uint8_t inverted[tinyrpc::RPC_PING_LEGACY_PAYLOAD_SIZE];
    tinyrpc::codec::encode_version_range({3, 2}, inverted);
    const auto upside_down =
        tinyrpc::codec::decode_version_range(BufferView(inverted, sizeof(inverted)));
    ASSERT_FALSE(upside_down.has_value());
    EXPECT_EQ(upside_down.error(), ErrorCode::MALFORMED_FRAME);
}

TEST(FrameTest, RoundTripsNegotiationWithFeatures) {
    tinyrpc::codec::Negotiation offer;
    offer.range = {1, 1};
    offer.features = tinyrpc::RPC_FEATURE_ZSTD_COMPRESSION;
    std::uint8_t payload[tinyrpc::RPC_PING_PAYLOAD_SIZE];
    tinyrpc::codec::encode_negotiation(offer, payload);

    const auto decoded = tinyrpc::codec::decode_negotiation(BufferView(payload, sizeof(payload)));
    ASSERT_TRUE(decoded.has_value()) << std::string(tinyrpc::to_string(decoded.error()));
    EXPECT_EQ(decoded->range.min, 1U);
    EXPECT_EQ(decoded->range.max, 1U);
    EXPECT_EQ(decoded->features, tinyrpc::RPC_FEATURE_ZSTD_COMPRESSION);

    // The range stays where it was on the wire, so a reader that only understands four
    // bytes still reads the same numbers.
    EXPECT_EQ(payload[0], 1U);
    EXPECT_EQ(payload[2], 1U);
    EXPECT_EQ(payload[4], 1U);
}

TEST(FrameTest, ReadsTheLegacyNegotiationShape) {
    // A peer that predates the feature bits sends four bytes; the reader must take them
    // as "no features" rather than reject the connection.
    std::uint8_t legacy[tinyrpc::RPC_PING_LEGACY_PAYLOAD_SIZE];
    tinyrpc::codec::encode_version_range({1, 1}, legacy);

    const auto decoded = tinyrpc::codec::decode_negotiation(BufferView(legacy, sizeof(legacy)));
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->range.min, 1U);
    EXPECT_EQ(decoded->features, 0U);

    const std::uint8_t truncated[3] = {1, 0, 1};
    const auto too_short =
        tinyrpc::codec::decode_negotiation(BufferView(truncated, sizeof(truncated)));
    ASSERT_FALSE(too_short.has_value());
    EXPECT_EQ(too_short.error(), ErrorCode::MALFORMED_FRAME);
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
    std::uint8_t payload[tinyrpc::RPC_PING_LEGACY_PAYLOAD_SIZE];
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
    // The four byte shape is still a legal PING payload: it is what the frame layer must
    // keep accepting, whether or not the peer knows about features.
    EXPECT_EQ(decoded->payload.size(), tinyrpc::RPC_PING_LEGACY_PAYLOAD_SIZE);
}

TEST(FrameTest, RoundTripsAPingCarryingFeatures) {
    tinyrpc::codec::Negotiation negotiation;
    negotiation.range = {1, 1};
    negotiation.features = tinyrpc::RPC_FEATURE_ZSTD_COMPRESSION;
    std::uint8_t payload[tinyrpc::RPC_PING_PAYLOAD_SIZE];
    tinyrpc::codec::encode_negotiation(negotiation, payload);

    Buffer buffer;
    const auto encoded = encode_frame(make_header(MessageType::PING, 11), BufferView(),
                                      BufferView(), BufferView(payload, sizeof(payload)), buffer);
    ASSERT_TRUE(encoded.has_value()) << std::string(tinyrpc::to_string(encoded.error()));

    const auto decoded = decode_frame(buffer.view());
    ASSERT_TRUE(decoded.has_value()) << std::string(tinyrpc::to_string(decoded.error()));
    const auto parsed = tinyrpc::codec::decode_negotiation(decoded->payload);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->features, tinyrpc::RPC_FEATURE_ZSTD_COMPRESSION);
}

TEST(FrameTest, RejectsPingWithRoutingOrWrongPayload) {
    std::uint8_t payload[tinyrpc::RPC_PING_LEGACY_PAYLOAD_SIZE];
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

// A metadata block of the three known tags round trips through a full frame, and
// the wire carries the flag: a peer that negotiated version 1 would reject it,
// which is why the encoder derives the flag from the block instead of trusting
// the caller.
TEST(FrameTest, RoundTripsMetadataBlock) {
    tinyrpc::codec::FrameMetadata metadata;
    metadata.deadline_unix_ms = 1'700'000'000'123ULL;
    metadata.span_id = 0x1122'3344'5566'7788ULL;
    tinyrpc::codec::TraceId trace_id{};
    for (std::size_t i = 0; i < trace_id.size(); ++i) {
        trace_id[i] = static_cast<std::uint8_t>(0xA0 + i);
    }
    metadata.trace_id = trace_id;

    Buffer buffer;
    const auto encoded =
        encode_frame(make_header(MessageType::UNARY_REQUEST, 21), metadata, BufferView("demo.Echo"),
                     BufferView("Call"), BufferView("body"), buffer);
    ASSERT_TRUE(encoded.has_value()) << std::string(tinyrpc::to_string(encoded.error()));

    const auto decoded = decode_frame(buffer.view());
    ASSERT_TRUE(decoded.has_value()) << std::string(tinyrpc::to_string(decoded.error()));
    EXPECT_NE(decoded->header.flags & static_cast<std::uint8_t>(FrameFlags::HAS_METADATA), 0U);
    EXPECT_EQ(decoded->metadata.deadline_unix_ms, 1'700'000'000'123ULL);
    EXPECT_EQ(decoded->metadata.span_id, 0x1122'3344'5566'7788ULL);
    EXPECT_EQ(decoded->metadata.trace_id, trace_id);
    EXPECT_EQ(decoded->payload.as_string_view(), std::string_view("body"));
    EXPECT_EQ(decoded->header.frame_size, buffer.size());
}

// The wait a peer suggests is one of the metadata fields, so it fits in the same block and
// costs one entry to whatever the answer already carried. A reply is where it belongs: the
// refusal that knows when its capacity comes back is the one that writes it.
TEST(FrameTest, RoundTripsTheWaitAReplySuggests) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    tinyrpc::codec::FrameMetadata metadata;
    metadata.retry_hint_ms = 250;

    Buffer with_hint;
    const auto encoded =
        encode_frame(make_header(MessageType::UNARY_RESPONSE, 21), metadata,
                     BufferView("demo.Echo"), BufferView("Call"), BufferView{}, with_hint);
    ASSERT_TRUE(encoded.has_value()) << std::string(tinyrpc::to_string(encoded.error()));

    const auto decoded = decode_frame(with_hint.view());
    ASSERT_TRUE(decoded.has_value()) << std::string(tinyrpc::to_string(decoded.error()));
    ASSERT_TRUE(decoded->metadata.retry_hint_ms.has_value());
    EXPECT_EQ(decoded->metadata.retry_hint_ms.value(), 250U);

    // One entry and the block's own length: the two byte entry header and the four byte value
    // behind one byte of varint. An answer whose only opinion is the wait pays for that and
    // nothing else.
    Buffer without;
    const auto plain =
        encode_frame(make_header(MessageType::UNARY_RESPONSE, 21), tinyrpc::codec::FrameMetadata{},
                     BufferView("demo.Echo"), BufferView("Call"), BufferView{}, without);
    ASSERT_TRUE(plain.has_value());
    EXPECT_EQ(with_hint.size() - without.size(),
              tinyrpc::codec::metadata_encoded_size(metadata) + 1U);
    // NOLINTEND(bugprone-unchecked-optional-access)
}

// A wait is four bytes or it is not a wait: a shorter value would be read past its end, and two
// of them have no single meaning.
TEST(FrameTest, RejectsARetryHintThatIsNotOneFourByteValue) {
    const std::uint8_t short_value[] = {0x07, 3, 1, 0, 0};
    const auto short_decoded = decode_metadata(BufferView(short_value, sizeof(short_value)));
    ASSERT_FALSE(short_decoded.has_value());
    EXPECT_EQ(short_decoded.error(), ErrorCode::MALFORMED_FRAME);

    const std::uint8_t twice[] = {0x07, 4, 1, 0, 0, 0, 0x07, 4, 2, 0, 0, 0};
    const auto twice_decoded = decode_metadata(BufferView(twice, sizeof(twice)));
    ASSERT_FALSE(twice_decoded.has_value());
    EXPECT_EQ(twice_decoded.error(), ErrorCode::MALFORMED_FRAME);
}

// No metadata means the version 1 frame shape: no flag, no length prefix, and
// therefore the same size the protocol had before this feature.
TEST(FrameTest, OmitsTheMetadataBlockWhenEmpty) {
    Buffer plain;
    const auto plain_encoded =
        encode_frame(make_header(MessageType::UNARY_REQUEST, 1), BufferView("svc"),
                     BufferView("method"), BufferView("x"), plain);
    ASSERT_TRUE(plain_encoded.has_value());

    Buffer with_empty_metadata;
    const auto encoded =
        encode_frame(make_header(MessageType::UNARY_REQUEST, 1), tinyrpc::codec::FrameMetadata{},
                     BufferView("svc"), BufferView("method"), BufferView("x"), with_empty_metadata);
    ASSERT_TRUE(encoded.has_value()) << std::string(tinyrpc::to_string(encoded.error()));
    EXPECT_EQ(plain.size(), with_empty_metadata.size());
    EXPECT_EQ(plain.size(), frame_total_size(3, 6, 1));

    const auto decoded = decode_frame(with_empty_metadata.view());
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->header.flags & static_cast<std::uint8_t>(FrameFlags::HAS_METADATA), 0U);
    EXPECT_TRUE(decoded->metadata.empty());
}

// The five argument overload has no metadata to attach, so a caller that sets the
// flag is told instead of silently losing the block.
TEST(FrameTest, RejectsMetadataFlagWithoutABlock) {
    FrameHeader header = make_header(MessageType::UNARY_REQUEST, 1);
    header.flags = static_cast<std::uint8_t>(FrameFlags::HAS_METADATA);
    Buffer buffer;
    const auto encoded =
        encode_frame(header, BufferView("svc"), BufferView("method"), BufferView(), buffer);
    ASSERT_FALSE(encoded.has_value());
    EXPECT_EQ(encoded.error(), ErrorCode::INVALID_ARGUMENT);
}

// A tag this build does not know must be skipped, not rejected: that is what
// keeps a later version able to add one.
TEST(FrameTest, SkipsUnknownMetadataTags) {
    std::uint8_t block[] = {0x7F, 3, 1, 2, 3,                  // unknown tag
                            0x01, 8, 1, 0, 0, 0, 0, 0, 0, 0};  // deadline = 1
    const auto decoded = decode_metadata(BufferView(block, sizeof(block)));
    ASSERT_TRUE(decoded.has_value()) << std::string(tinyrpc::to_string(decoded.error()));
    EXPECT_EQ(decoded->deadline_unix_ms, 1U);
    EXPECT_FALSE(decoded->trace_id.has_value());
}

// Two deadlines have no single meaning, and a known tag with the wrong value
// length would be read past its end: both are malformed rather than ignored.
TEST(FrameTest, RejectsMalformedMetadataBlocks) {
    const std::uint8_t duplicate[] = {0x01, 8, 1, 0, 0, 0, 0, 0, 0, 0,
                                      0x01, 8, 2, 0, 0, 0, 0, 0, 0, 0};
    const auto repeated = decode_metadata(BufferView(duplicate, sizeof(duplicate)));
    ASSERT_FALSE(repeated.has_value());
    EXPECT_EQ(repeated.error(), ErrorCode::MALFORMED_FRAME);

    const std::uint8_t short_trace[] = {0x02, 4, 1, 2, 3, 4};
    const auto short_value = decode_metadata(BufferView(short_trace, sizeof(short_trace)));
    ASSERT_FALSE(short_value.has_value());
    EXPECT_EQ(short_value.error(), ErrorCode::MALFORMED_FRAME);

    const std::uint8_t truncated[] = {0x01, 8, 1, 0};
    const auto cut = decode_metadata(BufferView(truncated, sizeof(truncated)));
    ASSERT_FALSE(cut.has_value());
    EXPECT_EQ(cut.error(), ErrorCode::TRUNCATED);

    const std::uint8_t lone_tag[] = {0x01};
    const auto header_only = decode_metadata(BufferView(lone_tag, sizeof(lone_tag)));
    ASSERT_FALSE(header_only.has_value());
    EXPECT_EQ(header_only.error(), ErrorCode::MALFORMED_FRAME);
}

// A block larger than the cap is refused before it is walked, so a peer cannot
// make the parser traverse megabytes of tag bytes.
TEST(FrameTest, RejectsOversizedMetadataBlock) {
    std::vector<std::uint8_t> bytes(tinyrpc::RPC_METADATA_MAX_SIZE + 1, 0x7F);
    const auto decoded = decode_metadata(BufferView(bytes.data(), bytes.size()));
    ASSERT_FALSE(decoded.has_value());
    EXPECT_EQ(decoded.error(), ErrorCode::LIMIT_EXCEEDED);
}

// A PING is answered before any dispatch, so it cannot carry metadata: the frame
// is refused at both ends instead of being answered with the block dropped.
TEST(FrameTest, RejectsPingWithMetadata) {
    std::uint8_t payload[tinyrpc::RPC_PING_LEGACY_PAYLOAD_SIZE];
    tinyrpc::codec::encode_version_range({1, 2}, payload);

    tinyrpc::codec::FrameMetadata metadata;
    metadata.deadline_unix_ms = 42;
    Buffer buffer;
    const auto encoded = encode_frame(make_header(MessageType::PING, 3), metadata, BufferView(),
                                      BufferView(), BufferView(payload, sizeof(payload)), buffer);
    ASSERT_FALSE(encoded.has_value());
    EXPECT_EQ(encoded.error(), ErrorCode::INVALID_ARGUMENT);
}

// The log suffix is only built when a trace or span is present, and its shape is
// what an operator greps for, so it is pinned here rather than left to a log line.
TEST(FrameTest, FormatsTraceFieldsForLogs) {
    EXPECT_TRUE(tinyrpc::codec::trace_log_fields(FrameMetadata{}).empty());

    FrameMetadata metadata;
    TraceId trace{};
    trace.fill(0xAB);
    metadata.trace_id = trace;
    metadata.span_id = 0x1F;
    EXPECT_EQ(tinyrpc::codec::trace_log_fields(metadata),
              " trace=abababababababababababababababab span=000000000000001f");
}

// A downstream hop keeps the trace id and takes a new span; the deadline is not
// inherited, because the child call has a budget of its own.
TEST(FrameTest, ChildMetadataKeepsTheTraceAndReplacesTheSpan) {
    FrameMetadata parent;
    TraceId trace{};
    trace.fill(0x5C);
    parent.trace_id = trace;
    parent.span_id = 7;
    parent.deadline_unix_ms = 123;

    const FrameMetadata child = tinyrpc::codec::child_metadata(parent, 9);
    EXPECT_EQ(child.trace_id, trace);
    EXPECT_EQ(child.span_id, 9U);
    EXPECT_FALSE(child.deadline_unix_ms.has_value());
}

TEST(FrameWindowUpdateTest, RoundTripsOneNumberOfCredit) {
    tinyrpc::codec::FrameHeader header;
    header.type = tinyrpc::codec::MessageType::STREAM_WINDOW_UPDATE;
    header.request_id = 9;
    std::uint8_t credit[tinyrpc::RPC_STREAM_WINDOW_UPDATE_PAYLOAD_SIZE];
    tinyrpc::codec::encode_window_update(65536, credit);
    tinyrpc::Buffer encoded;
    const auto framed =
        tinyrpc::codec::encode_frame(header, tinyrpc::BufferView{}, tinyrpc::BufferView{},
                                     tinyrpc::BufferView(credit, sizeof(credit)), encoded);
    ASSERT_TRUE(framed.has_value());

    const auto decoded = tinyrpc::codec::decode_frame(encoded.view());
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded.value().header.type, tinyrpc::codec::MessageType::STREAM_WINDOW_UPDATE);
    EXPECT_TRUE(decoded.value().service_name.empty());
    EXPECT_EQ(tinyrpc::codec::decode_window_update(decoded.value().payload), 65536U);
}

// The frame is a number: a route or a body of another width is not a smaller version of it,
// it is a different frame, and both ends refuse it.
TEST(FrameWindowUpdateTest, RefusesARouteOrABodyOfTheWrongWidth) {
    tinyrpc::codec::FrameHeader header;
    header.type = tinyrpc::codec::MessageType::STREAM_WINDOW_UPDATE;
    tinyrpc::Buffer encoded;
    EXPECT_FALSE(tinyrpc::codec::encode_frame(header, "svc", "method",
                                              tinyrpc::BufferView(std::string_view("abc")), encoded)
                     .has_value());
    EXPECT_FALSE(tinyrpc::codec::encode_frame(header, tinyrpc::BufferView{}, tinyrpc::BufferView{},
                                              tinyrpc::BufferView(std::string_view("abc")), encoded)
                     .has_value());
}

}  // namespace

// ---- merged from tests/frame_error_test.cpp ----

namespace frame_error_test {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::codec::decode_frame;
using tinyrpc::codec::decode_frame_header;
using tinyrpc::codec::decode_metadata;
using tinyrpc::codec::encode_frame;
using tinyrpc::codec::encode_frame_header;
using tinyrpc::codec::FrameFlags;
using tinyrpc::codec::FrameHeader;
using tinyrpc::codec::FrameMetadata;
using tinyrpc::codec::MessageType;
using tinyrpc::codec::RpcStatus;
using tinyrpc::codec::to_rpc_status;

struct StatusPair {
    ErrorCode error;
    RpcStatus status;
};

// The mapping the whole framework answers peers with. A code added without a
// decided status would otherwise reach a caller as INTERNAL_ERROR by default.
constexpr StatusPair kStatusTable[] = {
    {ErrorCode::OK, RpcStatus::OK},
    {ErrorCode::SERVICE_NOT_FOUND, RpcStatus::SERVICE_NOT_FOUND},
    {ErrorCode::METHOD_NOT_FOUND, RpcStatus::METHOD_NOT_FOUND},
    {ErrorCode::DEADLINE_EXCEEDED, RpcStatus::DEADLINE_EXCEEDED},
    {ErrorCode::CONNECTION_TIMEOUT, RpcStatus::DEADLINE_EXCEEDED},
    {ErrorCode::OVERLOADED, RpcStatus::OVERLOADED},
    {ErrorCode::RESOURCE_EXHAUSTED, RpcStatus::RESOURCE_EXHAUSTED},
    {ErrorCode::RPC_CANCELLED, RpcStatus::CANCELLED},
    {ErrorCode::UNAUTHENTICATED, RpcStatus::UNAUTHENTICATED},
    {ErrorCode::INVALID_ARGUMENT, RpcStatus::INVALID_REQUEST},
    {ErrorCode::MALFORMED_FRAME, RpcStatus::INVALID_REQUEST},
    {ErrorCode::LIMIT_EXCEEDED, RpcStatus::INVALID_REQUEST},
    {ErrorCode::NOT_SUPPORTED, RpcStatus::NOT_SUPPORTED},
    {ErrorCode::UNSUPPORTED_FRAME_TYPE, RpcStatus::NOT_SUPPORTED},
    {ErrorCode::UNSUPPORTED_VERSION, RpcStatus::NOT_SUPPORTED},
};

Buffer make_request(const FrameHeader& header, std::string_view service_name,
                    std::string_view method_name, std::string_view payload) {
    Buffer buffer;
    const auto encoded = encode_frame(header, BufferView(service_name), BufferView(method_name),
                                      BufferView(payload), buffer);
    EXPECT_TRUE(encoded.has_value()) << std::string(tinyrpc::to_string(encoded.error()));
    return buffer;
}

FrameHeader request_header(std::uint64_t request_id) {
    FrameHeader header;
    header.type = MessageType::UNARY_REQUEST;
    header.request_id = request_id;
    return header;
}

// A frame the header check accepts and the body check has to reject: two length
// prefixes and the payload between them are what the decoder walks.
Buffer hand_built_frame(const FrameHeader& header, const std::vector<std::uint8_t>& body) {
    Buffer buffer;
    const std::size_t total = tinyrpc::RPC_FRAME_HEADER_SIZE + body.size();
    FrameHeader announced = header;
    announced.frame_size = static_cast<std::uint32_t>(total);
    const auto room = buffer.writable(total);
    encode_frame_header(announced, room.data());
    std::uint8_t* cursor = room.data() + tinyrpc::RPC_FRAME_HEADER_SIZE;
    for (const std::uint8_t byte : body) {
        *cursor++ = byte;
    }
    buffer.commit(total);
    // The bytes are the author's, so the checksum is too: without it the decoder would
    // refuse the frame as a corrupted one before it ever reads the body.
    EXPECT_TRUE(
        tinyrpc::codec::seal_frame(tinyrpc::MutableBufferView(room.data(), total)).has_value());
    return buffer;
}

TEST(FrameErrorTest, MapsErrorsToPeerStatuses) {
    for (const StatusPair& pair : kStatusTable) {
        SCOPED_TRACE(static_cast<int>(pair.error));
        EXPECT_EQ(to_rpc_status(pair.error), pair.status);
    }
}

TEST(FrameErrorTest, FallsBackToInternalErrorForUnmappedCodes) {
    EXPECT_EQ(to_rpc_status(ErrorCode::PARSE_ERROR), RpcStatus::INTERNAL_ERROR);
    EXPECT_EQ(to_rpc_status(ErrorCode::IO_ERROR), RpcStatus::INTERNAL_ERROR);
}

TEST(FrameErrorTest, RejectsEveryHeaderFieldTheVersionDoesNotDefine) {
    const Buffer valid = make_request(request_header(1), "svc", "method", "body");

    std::string wrong_version = valid.to_string();
    wrong_version[2] = 2;
    EXPECT_EQ(decode_frame_header(BufferView(wrong_version)).error(),
              ErrorCode::UNSUPPORTED_VERSION);

    std::string unknown_type = valid.to_string();
    unknown_type[3] = 99;
    EXPECT_EQ(decode_frame_header(BufferView(unknown_type)).error(), ErrorCode::MALFORMED_FRAME);

    // 0x04 is now the compressed-payload flag, so a header may carry it; the bits above it
    // are still reserved and still rejected.
    std::string compressed_flag = valid.to_string();
    compressed_flag[4] = static_cast<char>(0x04);
    EXPECT_TRUE(decode_frame_header(BufferView(compressed_flag)).has_value());

    // 0x08 is the frame checksum now, so the lowest reserved bit is 0x10.
    std::string reserved_flag = valid.to_string();
    reserved_flag[4] = static_cast<char>(0x10);
    EXPECT_EQ(decode_frame_header(BufferView(reserved_flag)).error(), ErrorCode::MALFORMED_FRAME);

    std::string unknown_status = valid.to_string();
    unknown_status[5] = 99;
    EXPECT_EQ(decode_frame_header(BufferView(unknown_status)).error(), ErrorCode::MALFORMED_FRAME);

    std::string reserved_field = valid.to_string();
    reserved_field[6] = 1;
    EXPECT_EQ(decode_frame_header(BufferView(reserved_field)).error(), ErrorCode::MALFORMED_FRAME);

    std::string short_frame = valid.to_string();
    ::tinyrpc::codec::internal::store_u32_le(
        reinterpret_cast<std::uint8_t*>(short_frame.data()) + 16,
        static_cast<std::uint32_t>(tinyrpc::RPC_FRAME_HEADER_SIZE - 1));
    EXPECT_EQ(decode_frame_header(BufferView(short_frame)).error(), ErrorCode::MALFORMED_FRAME);

    std::string huge_frame = valid.to_string();
    ::tinyrpc::codec::internal::store_u32_le(
        reinterpret_cast<std::uint8_t*>(huge_frame.data()) + 16,
        static_cast<std::uint32_t>(tinyrpc::RPC_FRAME_MAX_TOTAL_SIZE) + 1);
    EXPECT_EQ(decode_frame_header(BufferView(huge_frame)).error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(FrameErrorTest, RejectsTheEndStreamFlagAtTheBodyLayer) {
    // The flag stays refused now that streaming exists: a stream ends with a STREAM_END
    // frame, and a second way to say "done" only makes a half closed peer ambiguous.
    std::string end_stream = make_request(request_header(3), "svc", "method", "body").to_string();
    end_stream[4] = static_cast<char>(FrameFlags::END_STREAM);
    EXPECT_EQ(decode_frame(BufferView(end_stream)).error(), ErrorCode::UNSUPPORTED_FRAME_TYPE);
}

TEST(FrameErrorTest, ReportsATruncatedBody) {
    const std::string whole = make_request(request_header(4), "svc", "method", "body").to_string();
    const std::string prefix = whole.substr(0, whole.size() - 1);
    EXPECT_EQ(decode_frame(BufferView(prefix)).error(), ErrorCode::TRUNCATED);
}

TEST(FrameErrorTest, RejectsARequestWithoutRouting) {
    // service name empty, method name one byte.
    const Buffer frame = hand_built_frame(request_header(5), {0x00, 0x01, 'm'});
    EXPECT_EQ(decode_frame(frame.view()).error(), ErrorCode::MALFORMED_FRAME);
}

TEST(FrameErrorTest, RejectsMetadataTheVersionCannotCarry) {
    const Buffer encoded = make_request(request_header(6), "svc", "method", "body");
    std::string with_flag = encoded.to_string();
    with_flag[4] = static_cast<char>(FrameFlags::HAS_METADATA);
    // The flag claims a metadata block the body does not have: the first varint
    // is the service name length, so the block parses as garbage.
    EXPECT_FALSE(decode_frame(BufferView(with_flag)).has_value());
}

TEST(FrameErrorTest, RejectsMetadataBlocksThatBreakTheirShape) {
    const std::vector<std::uint8_t> too_big(tinyrpc::RPC_METADATA_MAX_SIZE + 1, 0);
    EXPECT_EQ(decode_metadata(BufferView(too_big.data(), too_big.size())).error(),
              ErrorCode::LIMIT_EXCEEDED);

    const std::uint8_t one_byte[] = {0x01};
    EXPECT_EQ(decode_metadata(BufferView(one_byte, 1)).error(), ErrorCode::MALFORMED_FRAME);

    const std::uint8_t cut_value[] = {0x01, 0x08, 0x00};
    EXPECT_EQ(decode_metadata(BufferView(cut_value, 3)).error(), ErrorCode::TRUNCATED);

    const std::uint8_t duplicate[] = {0x01, 0x08, 1, 2, 3, 4, 5, 6, 7, 8,
                                      0x01, 0x08, 1, 2, 3, 4, 5, 6, 7, 8};
    EXPECT_EQ(decode_metadata(BufferView(duplicate, sizeof(duplicate))).error(),
              ErrorCode::MALFORMED_FRAME);

    const std::uint8_t short_trace[] = {0x02, 0x08, 1, 2, 3, 4, 5, 6, 7, 8};
    EXPECT_EQ(decode_metadata(BufferView(short_trace, sizeof(short_trace))).error(),
              ErrorCode::MALFORMED_FRAME);

    const std::uint8_t short_span[] = {0x03, 0x02, 1, 2};
    EXPECT_EQ(decode_metadata(BufferView(short_span, sizeof(short_span))).error(),
              ErrorCode::MALFORMED_FRAME);
}

TEST(FrameErrorTest, SkipsTagsThisBuildDoesNotKnow) {
    const std::uint8_t unknown[] = {0x63, 0x02, 0xAA, 0xBB};
    const auto parsed = decode_metadata(BufferView(unknown, sizeof(unknown)));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_TRUE(parsed->empty());
}

// A START opens a stream, so it has to say which service it is for: there is no second
// chance, because the frames that follow carry the id and nothing else. Built by hand
// because the encoder refuses to produce what the decoder would reject.
TEST(FrameErrorTest, RejectsAStreamStartWithoutRouting) {
    FrameHeader header = request_header(20);
    header.type = MessageType::STREAM_START;
    const Buffer frame = hand_built_frame(header, {0x00, 0x00});
    EXPECT_EQ(decode_frame(frame.view()).error(), ErrorCode::MALFORMED_FRAME);
}

// The names travelled with START. A message that repeats them is refused rather than
// ignored: a peer that believed it could re-route a stream has a bug worth surfacing.
TEST(FrameErrorTest, RejectsRoutingOnAStreamMessage) {
    FrameHeader header = request_header(21);
    header.type = MessageType::STREAM_MESSAGE;
    const Buffer frame = hand_built_frame(header, {0x03, 's', 'v', 'c', 0x01, 'm', 'b', 'o', 'd'});
    EXPECT_EQ(decode_frame(frame.view()).error(), ErrorCode::MALFORMED_FRAME);
}

// END is a verdict, not a message: a payload on it is data the peer meant to send before
// closing, and reading it as a status-only frame would lose it silently.
TEST(FrameErrorTest, RejectsAPayloadOnAStreamEnd) {
    FrameHeader header = request_header(22);
    header.type = MessageType::STREAM_END;
    const Buffer frame = hand_built_frame(header, {0x00, 0x00, 'b'});
    EXPECT_EQ(decode_frame(frame.view()).error(), ErrorCode::MALFORMED_FRAME);
}

TEST(FrameErrorTest, RejectsWhatTheEncoderCannotExpress) {
    Buffer buffer;
    const BufferView payload("body");

    // Streaming frames are encodable now, but only in the shapes the decoder accepts: a
    // START with routing, a MESSAGE and an END with none, and an END without a payload.
    FrameHeader routed_message = request_header(7);
    routed_message.type = MessageType::STREAM_MESSAGE;
    EXPECT_EQ(encode_frame(routed_message, BufferView("svc"), BufferView("method"), payload, buffer)
                  .error(),
              ErrorCode::INVALID_ARGUMENT);

    FrameHeader unrouted_start = request_header(11);
    unrouted_start.type = MessageType::STREAM_START;
    EXPECT_EQ(encode_frame(unrouted_start, BufferView(""), BufferView(""), payload, buffer).error(),
              ErrorCode::INVALID_ARGUMENT);

    FrameHeader end_with_payload = request_header(12);
    end_with_payload.type = MessageType::STREAM_END;
    EXPECT_EQ(
        encode_frame(end_with_payload, BufferView(""), BufferView(""), payload, buffer).error(),
        ErrorCode::INVALID_ARGUMENT);

    FrameHeader reserved_flags = request_header(8);
    reserved_flags.flags = 0x10;
    EXPECT_EQ(encode_frame(reserved_flags, BufferView("svc"), BufferView("method"), payload, buffer)
                  .error(),
              ErrorCode::INVALID_ARGUMENT);

    FrameHeader unknown_status = request_header(9);
    unknown_status.status = static_cast<RpcStatus>(99);
    EXPECT_EQ(encode_frame(unknown_status, BufferView("svc"), BufferView("method"), payload, buffer)
                  .error(),
              ErrorCode::INVALID_ARGUMENT);

    FrameHeader without_routing = request_header(10);
    EXPECT_EQ(
        encode_frame(without_routing, BufferView(""), BufferView(""), payload, buffer).error(),
        ErrorCode::INVALID_ARGUMENT);

    FrameHeader ping;
    ping.type = MessageType::PING;
    EXPECT_EQ(encode_frame(ping, BufferView("svc"), BufferView(""), payload, buffer).error(),
              ErrorCode::INVALID_ARGUMENT);
}

TEST(FrameErrorTest, RejectsAMetadataFlagTheEncoderHasToInvent) {
    Buffer buffer;
    FrameHeader header = request_header(11);
    header.flags = static_cast<std::uint8_t>(FrameFlags::HAS_METADATA);
    const auto encoded = encode_frame(header, FrameMetadata{}, BufferView("svc"),
                                      BufferView("method"), BufferView("body"), buffer);
    ASSERT_TRUE(encoded.has_value());
    // The flag follows the block: empty metadata clears it rather than shipping
    // a wasted varint.
    EXPECT_EQ(static_cast<std::uint8_t>(buffer.view()[4]) &
                  static_cast<std::uint8_t>(FrameFlags::HAS_METADATA),
              0);
}

}  // namespace frame_error_test

// The wire format is the one thing a header-only library cannot fix after a release:
// a peer that reads different bytes is a different protocol. These cases pin the bytes
// of the two shapes every existing deployment already speaks, so a refactor of the
// encoder fails here instead of in the field, and they pin the metadata bound the
// receiver enforces.
namespace frame_wire_golden_test {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::RPC_FRAME_HEADER_SIZE;
using tinyrpc::RPC_METADATA_MAX_SIZE;
using tinyrpc::codec::decode_frame;
using tinyrpc::codec::decode_frame_header;
using tinyrpc::codec::decode_metadata;
using tinyrpc::codec::encode_frame;
using tinyrpc::codec::encode_frame_header;
using tinyrpc::codec::FrameFlags;
using tinyrpc::codec::FrameHeader;
using tinyrpc::codec::FrameMetadata;
using tinyrpc::codec::MessageType;
using tinyrpc::codec::RpcStatus;

FrameHeader request_header(std::uint64_t request_id) {
    FrameHeader header;
    header.type = MessageType::UNARY_REQUEST;
    header.request_id = request_id;
    return header;
}

// A metadata block of exactly `size` bytes made of entries this build does not know:
// a tag byte, a u8 length and that many value bytes. The reader skips them, so what the
// case measures is the bound and nothing else. `size` must be reachable with entries of
// two plus at most 255 bytes.
std::vector<std::uint8_t> unknown_block(std::size_t size) {
    std::vector<std::uint8_t> block;
    block.reserve(size);
    while (block.size() < size) {
        const std::size_t remaining = size - block.size();
        const std::size_t value = remaining - 2 < 255 ? remaining - 2 : 255;
        block.push_back(200);
        block.push_back(static_cast<std::uint8_t>(value));
        block.insert(block.end(), value, 0x00);
    }
    return block;
}

TEST(FrameWireGoldenTest, KeepsTheBareRequestBytesUnchanged) {
    Buffer buffer;
    ASSERT_TRUE(encode_frame(request_header(42), BufferView("a.b"), BufferView("c"),
                             BufferView("hi"), buffer)
                    .has_value());
    const std::vector<std::uint8_t> expected{
        0x52, 0x54,                                      // magic, 'T' | 'R' << 8
        0x01,                                            // header layout version
        0x01,                                            // UNARY_REQUEST
        0x00,                                            // no flags
        0x00,                                            // OK
        0x00, 0x00,                                      // reserved, must stay zero
        0x2A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,  // request id 42
        0x20, 0x00, 0x00, 0x00,                          // frame size, 32
        0x6F, 0xFE, 0xCF, 0x38,                          // checksum of the bytes below
        0x03, 'a',  '.',  'b',                           // service name
        0x01, 'c',                                       // method name
        'h',  'i',                                       // payload
    };
    ASSERT_EQ(buffer.size(), expected.size());
    EXPECT_TRUE(std::equal(expected.begin(), expected.end(), buffer.view().data()));
}

TEST(FrameWireGoldenTest, KeepsTheMetadataBlockBytesUnchanged) {
    Buffer buffer;
    FrameMetadata metadata;
    metadata.deadline_unix_ms = 0x0102030405060708ULL;
    ASSERT_TRUE(encode_frame(request_header(42), metadata, BufferView("a.b"), BufferView("c"),
                             BufferView("hi"), buffer)
                    .has_value());
    const std::vector<std::uint8_t> expected{
        0x52, 0x54,                                      // magic
        0x01,                                            // header layout version
        0x01,                                            // UNARY_REQUEST
        0x02,                                            // HAS_METADATA
        0x00,                                            // OK
        0x00, 0x00,                                      // reserved
        0x2A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,  // request id 42
        0x2B, 0x00, 0x00, 0x00,                          // frame size, 43
        0x3F, 0x8A, 0x26, 0x4F,                          // checksum of the bytes below
        0x0A,                                            // metadata block size, 10
        0x01, 0x08,                                      // DEADLINE_UNIX_MS, eight bytes
        0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,  // deadline, little endian
        0x03, 'a',  '.',  'b',                           // service name
        0x01, 'c',                                       // method name
        'h',  'i',                                       // payload
    };
    ASSERT_EQ(buffer.size(), expected.size());
    EXPECT_TRUE(std::equal(expected.begin(), expected.end(), buffer.view().data()));
}

TEST(FrameWireGoldenTest, AcceptsABlockAtTheLibraryBoundAndRefusesOneByteOver) {
    const std::vector<std::uint8_t> block = unknown_block(RPC_METADATA_MAX_SIZE);
    ASSERT_EQ(block.size(), RPC_METADATA_MAX_SIZE);
    const auto accepted = decode_metadata(BufferView(block.data(), block.size()));
    ASSERT_TRUE(accepted.has_value()) << std::string(tinyrpc::to_string(accepted.error()));
    EXPECT_TRUE(accepted.value().empty());

    const std::vector<std::uint8_t> over = unknown_block(RPC_METADATA_MAX_SIZE + 1);
    ASSERT_EQ(over.size(), RPC_METADATA_MAX_SIZE + 1);
    EXPECT_EQ(decode_metadata(BufferView(over.data(), over.size())).error(),
              ErrorCode::LIMIT_EXCEEDED);
}

// The bound is a parameter because a receiver may cap the block tighter than the library
// does: the same bytes are accepted at one bound and refused at the other.
TEST(FrameWireGoldenTest, LetsAReceiverTightenTheBound) {
    const std::vector<std::uint8_t> block = unknown_block(300);
    ASSERT_TRUE(decode_metadata(BufferView(block.data(), block.size())).has_value());
    EXPECT_EQ(decode_metadata(BufferView(block.data(), block.size()), 128).error(),
              ErrorCode::LIMIT_EXCEEDED);
}

TEST(FrameWireGoldenTest, AppliesTheBoundWhileDecodingAWholeFrame) {
    // Hand assembled, because the encoder rejects a block this large at encode time:
    // this is the frame a peer may legally send, and the one a receiver with a tighter
    // bound has to refuse. Block of 300 bytes, varint 0xAC 0x02.
    const std::vector<std::uint8_t> block = unknown_block(300);
    FrameHeader header = request_header(7);
    header.flags = static_cast<std::uint8_t>(FrameFlags::HAS_METADATA);

    std::vector<std::uint8_t> body{0xAC, 0x02};
    body.insert(body.end(), block.begin(), block.end());
    body.push_back(0x01);
    body.push_back('s');
    body.push_back(0x01);
    body.push_back('m');
    header.frame_size = static_cast<std::uint32_t>(RPC_FRAME_HEADER_SIZE + body.size());

    std::vector<std::uint8_t> wire(RPC_FRAME_HEADER_SIZE);
    encode_frame_header(header, wire.data());
    wire.insert(wire.end(), body.begin(), body.end());
    ASSERT_TRUE(tinyrpc::codec::seal_frame(tinyrpc::MutableBufferView(wire.data(), wire.size()))
                    .has_value());

    const auto parsed_header = decode_frame_header(BufferView(wire.data(), wire.size()));
    ASSERT_TRUE(parsed_header.has_value());

    const auto accepted = decode_frame(parsed_header.value(), BufferView(wire.data(), wire.size()));
    ASSERT_TRUE(accepted.has_value()) << std::string(tinyrpc::to_string(accepted.error()));
    EXPECT_EQ(accepted.value().service_name.as_string_view(), "s");
    EXPECT_EQ(accepted.value().method_name.as_string_view(), "m");

    EXPECT_EQ(
        decode_frame(parsed_header.value(), BufferView(wire.data(), wire.size()), 128).error(),
        ErrorCode::LIMIT_EXCEEDED);
}

}  // namespace frame_wire_golden_test

// Version 3 reuses one reserved streaming type as a control frame. These pin the shape
// that makes a cancel a control frame instead of the first frame of a stream: an id, and
// nothing else on it.
namespace frame_cancel_test {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::RPC_FRAME_HEADER_SIZE;
using tinyrpc::codec::decode_frame;
using tinyrpc::codec::encode_frame;
using tinyrpc::codec::encode_frame_header;
using tinyrpc::codec::FrameFlags;
using tinyrpc::codec::FrameHeader;
using tinyrpc::codec::MessageType;

// Assembled by hand, because encode_frame refuses to produce the shapes these cases are
// about. This is what a peer could put on the wire.
std::vector<std::uint8_t> raw_cancel(std::uint8_t flags, const std::vector<std::uint8_t>& body) {
    FrameHeader header{};
    header.type = MessageType::STREAM_CANCEL;
    header.request_id = 11;
    header.flags = flags;
    header.frame_size = static_cast<std::uint32_t>(RPC_FRAME_HEADER_SIZE + body.size());
    std::vector<std::uint8_t> wire(RPC_FRAME_HEADER_SIZE + static_cast<std::size_t>(body.size()));
    encode_frame_header(header, wire.data());
    if (!body.empty()) {
        std::copy(body.begin(), body.end(),
                  wire.begin() + static_cast<std::vector<std::uint8_t>::difference_type>(
                                     RPC_FRAME_HEADER_SIZE));
    }
    EXPECT_TRUE(tinyrpc::codec::seal_frame(tinyrpc::MutableBufferView(wire.data(), wire.size()))
                    .has_value());
    return wire;
}

TEST(FrameCancelTest, RoundTripsACancelThatCarriesOnlyAnId) {
    FrameHeader header{};
    header.type = MessageType::STREAM_CANCEL;
    header.request_id = 4242;
    Buffer encoded;
    const auto framed = encode_frame(header, BufferView{}, BufferView{}, BufferView{}, encoded);
    ASSERT_TRUE(framed.has_value()) << std::string(tinyrpc::to_string(framed.error()));

    const auto decoded = decode_frame(encoded.view());
    ASSERT_TRUE(decoded.has_value()) << std::string(tinyrpc::to_string(decoded.error()));
    EXPECT_EQ(decoded.value().header.type, MessageType::STREAM_CANCEL);
    EXPECT_EQ(decoded.value().header.request_id, 4242U);
    EXPECT_EQ(decoded.value().payload.size(), 0U);
    EXPECT_EQ(decoded.value().service_name.size(), 0U);
}

TEST(FrameCancelTest, RefusesToEncodeACancelThatCarriesABody) {
    FrameHeader header{};
    header.type = MessageType::STREAM_CANCEL;
    header.request_id = 7;
    Buffer encoded;
    EXPECT_EQ(encode_frame(header, BufferView{}, BufferView{}, BufferView("x"), encoded).error(),
              ErrorCode::INVALID_ARGUMENT);
    // Nothing was written, so a rejected encode leaves the writer's buffer usable.
    EXPECT_EQ(encoded.size(), 0U);
}

TEST(FrameCancelTest, RefusesACancelThatCarriesABody) {
    const std::vector<std::uint8_t> wire = raw_cancel(0, {0x00, 0x00, 'x'});
    EXPECT_EQ(decode_frame(BufferView(wire.data(), wire.size())).error(),
              ErrorCode::MALFORMED_FRAME);
}

TEST(FrameCancelTest, RefusesACancelThatCarriesMetadata) {
    const std::vector<std::uint8_t> wire =
        raw_cancel(static_cast<std::uint8_t>(FrameFlags::HAS_METADATA), {0x00, 0x00, 0x00});
    EXPECT_EQ(decode_frame(BufferView(wire.data(), wire.size())).error(),
              ErrorCode::MALFORMED_FRAME);
}

}  // namespace frame_cancel_test

// The three tags an interceptor link needs: a credential, a dedup key and the
// identity the server resolved. They travel in the same block as the deadline, which
// is why the block had to grow a tag at all rather than a second header field.
namespace frame_credential_tags_test {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::codec::decode_frame;
using tinyrpc::codec::decode_metadata;
using tinyrpc::codec::encode_frame;
using tinyrpc::codec::FrameHeader;
using tinyrpc::codec::FrameMetadata;
using tinyrpc::codec::MessageType;
using tinyrpc::codec::RPC_METADATA_IDEMPOTENCY_KEY_SIZE;
using tinyrpc::codec::RPC_METADATA_MAX_IDENTITY_SIZE;
using tinyrpc::codec::RPC_METADATA_MAX_TOKEN_SIZE;

FrameHeader request_header(std::uint64_t request_id) {
    FrameHeader header;
    header.type = MessageType::UNARY_REQUEST;
    header.request_id = request_id;
    return header;
}

std::string bytes_of(std::size_t size, char fill) {
    return std::string(size, fill);
}

TEST(FrameCredentialTagsTest, RoundTripsCredentialKeyAndIdentity) {
    FrameMetadata metadata;
    metadata.auth_token = bytes_of(40, 't');
    metadata.idempotency_key = bytes_of(RPC_METADATA_IDEMPOTENCY_KEY_SIZE, 'k');
    metadata.caller_identity = "svc-a";

    Buffer buffer;
    const auto encoded = encode_frame(request_header(1), metadata, BufferView("svc"),
                                      BufferView("method"), BufferView("body"), buffer);
    ASSERT_TRUE(encoded.has_value()) << std::string(tinyrpc::to_string(encoded.error()));

    const auto decoded = decode_frame(buffer.view());
    ASSERT_TRUE(decoded.has_value()) << std::string(tinyrpc::to_string(decoded.error()));
    EXPECT_EQ(decoded->metadata.auth_token, metadata.auth_token);
    EXPECT_EQ(decoded->metadata.idempotency_key, metadata.idempotency_key);
    EXPECT_EQ(decoded->metadata.caller_identity, metadata.caller_identity);
}

// A 323 byte block fits the library bound and not a receiver that caps the block at a
// quarter of it: the bound is a parameter precisely so one build can accept the large one
// and refuse the small one without a second encoder.
TEST(FrameCredentialTagsTest, LetsAReceiverCapTheBlockTighterThanTheLibraryDoes) {
    FrameMetadata metadata;
    metadata.auth_token = bytes_of(RPC_METADATA_MAX_TOKEN_SIZE, 't');
    metadata.caller_identity = bytes_of(RPC_METADATA_MAX_IDENTITY_SIZE, 'i');
    const std::size_t block_size = tinyrpc::codec::metadata_encoded_size(metadata);
    ASSERT_GT(block_size, 256U);
    ASSERT_LT(block_size, tinyrpc::RPC_METADATA_MAX_SIZE);

    // The encoder takes the same bound, so it refuses to write what the receiver would
    // refuse to read instead of leaving the mismatch to the wire.
    Buffer refused;
    const auto too_wide = encode_frame(request_header(1), metadata, BufferView("svc"),
                                       BufferView("method"), BufferView(), refused, 256);
    ASSERT_FALSE(too_wide.has_value());
    EXPECT_EQ(too_wide.error(), ErrorCode::LIMIT_EXCEEDED);
    EXPECT_EQ(refused.size(), 0U);

    Buffer accepted;
    const auto wide = encode_frame(request_header(1), metadata, BufferView("svc"),
                                   BufferView("method"), BufferView(), accepted);
    ASSERT_TRUE(wide.has_value()) << std::string(tinyrpc::to_string(wide.error()));

    // The same bytes under the two bounds: a receiver that capped the block refuses the
    // frame instead of walking a block it never promised to accept.
    const auto header = tinyrpc::codec::decode_frame_header(accepted.view());
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(decode_frame(header.value(), accepted.view(), 256).error(),
              ErrorCode::LIMIT_EXCEEDED);
    const auto under_the_library_bound = decode_frame(accepted.view());
    ASSERT_TRUE(under_the_library_bound.has_value())
        << std::string(tinyrpc::to_string(under_the_library_bound.error()));
    EXPECT_EQ(under_the_library_bound->metadata.auth_token, metadata.auth_token);
}

// Each field has a width of its own: a one byte length cannot describe a 256 byte
// token, and a truncated dedup key would dedup two different calls together.
TEST(FrameCredentialTagsTest, RejectsAFieldWiderThanItsOwnLimit) {
    FrameMetadata long_token;
    long_token.auth_token = bytes_of(RPC_METADATA_MAX_TOKEN_SIZE + 1, 't');
    Buffer buffer;
    EXPECT_EQ(encode_frame(request_header(1), long_token, BufferView("svc"), BufferView("method"),
                           BufferView(), buffer)
                  .error(),
              ErrorCode::INVALID_ARGUMENT);

    FrameMetadata empty_token;
    empty_token.auth_token = std::string();
    EXPECT_EQ(encode_frame(request_header(1), empty_token, BufferView("svc"), BufferView("method"),
                           BufferView(), buffer)
                  .error(),
              ErrorCode::INVALID_ARGUMENT);

    FrameMetadata short_key;
    short_key.idempotency_key = bytes_of(RPC_METADATA_IDEMPOTENCY_KEY_SIZE - 1, 'k');
    EXPECT_EQ(encode_frame(request_header(1), short_key, BufferView("svc"), BufferView("method"),
                           BufferView(), buffer)
                  .error(),
              ErrorCode::INVALID_ARGUMENT);

    FrameMetadata long_identity;
    long_identity.caller_identity = bytes_of(RPC_METADATA_MAX_IDENTITY_SIZE + 1, 'i');
    EXPECT_EQ(encode_frame(request_header(1), long_identity, BufferView("svc"),
                           BufferView("method"), BufferView(), buffer)
                  .error(),
              ErrorCode::INVALID_ARGUMENT);
}

// The decoder is the side that has to reject what a hostile peer writes: an empty
// credential, a dedup key of the wrong width and the same identity twice.
TEST(FrameCredentialTagsTest, RejectsMalformedCredentialTags) {
    const std::uint8_t empty_token[] = {0x04, 0};
    EXPECT_EQ(decode_metadata(BufferView(empty_token, sizeof(empty_token))).error(),
              ErrorCode::MALFORMED_FRAME);

    const std::uint8_t short_key[] = {0x05, 4, 'k', 'e', 'y', '1'};
    EXPECT_EQ(decode_metadata(BufferView(short_key, sizeof(short_key))).error(),
              ErrorCode::MALFORMED_FRAME);

    const std::uint8_t repeated_token[] = {0x04, 1, 'a', 0x04, 1, 'b'};
    EXPECT_EQ(decode_metadata(BufferView(repeated_token, sizeof(repeated_token))).error(),
              ErrorCode::MALFORMED_FRAME);

    // 65 bytes of identity: the tag width allows it, the field limit does not.
    std::vector<std::uint8_t> long_identity = {0x06, 65};
    long_identity.resize(2 + 65, 'i');
    EXPECT_EQ(decode_metadata(BufferView(long_identity.data(), long_identity.size())).error(),
              ErrorCode::MALFORMED_FRAME);
}

// The size the encoder budgets for and the size it writes have to be the same number;
// a block that disagrees is a frame the peer reads one byte short.
TEST(FrameCredentialTagsTest, SizesTheBlockItWrites) {
    FrameMetadata metadata;
    metadata.deadline_unix_ms = 7;
    metadata.auth_token = bytes_of(10, 't');
    metadata.idempotency_key = bytes_of(RPC_METADATA_IDEMPOTENCY_KEY_SIZE, 'k');
    metadata.caller_identity = "svc-a";

    const std::size_t expected = 2 + 8 + 2 + 10 + 2 + RPC_METADATA_IDEMPOTENCY_KEY_SIZE + 2 + 5;
    EXPECT_EQ(tinyrpc::codec::metadata_encoded_size(metadata), expected);

    Buffer buffer;
    const auto encoded = encode_frame(request_header(1), metadata, BufferView("svc"),
                                      BufferView("method"), BufferView(), buffer);
    ASSERT_TRUE(encoded.has_value());
    const auto header = tinyrpc::codec::decode_frame_header(buffer.view());
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(buffer.size(), header->frame_size);
}

}  // namespace frame_credential_tags_test

// The checksum is part of every header: the value covers the header and the body together,
// so a flipped bit in either part is refused before anything is read out of the frame.
namespace {

TEST(FrameChecksumTest, RoundTripsAndCoversHeaderAndBody) {
    tinyrpc::codec::FrameHeader header;
    header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
    header.request_id = 4242;
    const tinyrpc::BufferView payload("payload bytes");
    tinyrpc::Buffer encoded;
    ASSERT_TRUE(tinyrpc::codec::encode_frame(header, "svc", "mth", payload, encoded).has_value());
    // The header carries the field whether or not the caller asked for anything.
    EXPECT_EQ(encoded.size(), tinyrpc::codec::frame_total_size(0, 3, 3, payload.size()));
    EXPECT_EQ(encoded.size(), tinyrpc::RPC_FRAME_HEADER_SIZE + 1U + 3U + 1U + 3U + payload.size());

    const tinyrpc::Expected<tinyrpc::codec::FrameHeader> parsed =
        tinyrpc::codec::decode_frame_header(encoded.view());
    ASSERT_TRUE(parsed.has_value()) << tinyrpc::to_string(parsed.error());
    EXPECT_NE(parsed->checksum, 0U);

    const tinyrpc::Expected<tinyrpc::codec::Frame> frame =
        tinyrpc::codec::decode_frame(parsed.value(), encoded.view());
    ASSERT_TRUE(frame.has_value()) << tinyrpc::to_string(frame.error());
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(frame->service_name.data()),
                          frame->service_name.size()),
              "svc");
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(frame->method_name.data()),
                          frame->method_name.size()),
              "mth");
    EXPECT_EQ(
        std::string(reinterpret_cast<const char*>(frame->payload.data()), frame->payload.size()),
        "payload bytes");
}

TEST(FrameChecksumTest, RefusesAFlippedBitInTheBody) {
    tinyrpc::codec::FrameHeader header;
    header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
    tinyrpc::Buffer encoded;
    ASSERT_TRUE(
        tinyrpc::codec::encode_frame(header, "svc", "mth", tinyrpc::BufferView("body"), encoded)
            .has_value());
    const std::string wire = encoded.to_string();
    std::string corrupted = wire;
    corrupted.back() = static_cast<char>(corrupted.back() ^ 0x01);

    const tinyrpc::Expected<tinyrpc::codec::FrameHeader> parsed =
        tinyrpc::codec::decode_frame_header(
            tinyrpc::BufferView(corrupted.data(), corrupted.size()));
    ASSERT_TRUE(parsed.has_value());
    const tinyrpc::Expected<tinyrpc::codec::Frame> frame = tinyrpc::codec::decode_frame(
        parsed.value(), tinyrpc::BufferView(corrupted.data(), corrupted.size()));
    ASSERT_FALSE(frame.has_value());
    EXPECT_EQ(frame.error(), tinyrpc::ErrorCode::FRAME_CHECKSUM_MISMATCH);
}

// The header is inside the covered range: a corrupted request id is caught as well, which is
// the case a body-only checksum would miss.
TEST(FrameChecksumTest, RefusesAFlippedBitInTheHeader) {
    tinyrpc::codec::FrameHeader header;
    header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
    header.request_id = 9;
    tinyrpc::Buffer encoded;
    ASSERT_TRUE(
        tinyrpc::codec::encode_frame(header, "svc", "mth", tinyrpc::BufferView("body"), encoded)
            .has_value());
    std::string corrupted = encoded.to_string();
    corrupted[8] = static_cast<char>(corrupted[8] ^ 0x40);

    const tinyrpc::Expected<tinyrpc::codec::FrameHeader> parsed =
        tinyrpc::codec::decode_frame_header(
            tinyrpc::BufferView(corrupted.data(), corrupted.size()));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->request_id, 9U ^ 0x40U);
    const tinyrpc::Expected<tinyrpc::codec::Frame> frame = tinyrpc::codec::decode_frame(
        parsed.value(), tinyrpc::BufferView(corrupted.data(), corrupted.size()));
    ASSERT_FALSE(frame.has_value());
    EXPECT_EQ(frame.error(), tinyrpc::ErrorCode::FRAME_CHECKSUM_MISMATCH);
}

// A read can split the header, so a short one is an unfinished frame and not a malformed
// one. Deciding otherwise would close a healthy connection once per split header.
TEST(FrameChecksumTest, AsksForMoreBytesWhenTheHeaderIsSplit) {
    tinyrpc::codec::FrameHeader header;
    header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
    tinyrpc::Buffer encoded;
    ASSERT_TRUE(
        tinyrpc::codec::encode_frame(header, "svc", "mth", tinyrpc::BufferView("body"), encoded)
            .has_value());

    for (const std::size_t available : {std::size_t{1}, tinyrpc::RPC_FRAME_HEADER_SIZE - 1U}) {
        const auto split = tinyrpc::codec::decode_frame_header(encoded.view().first(available));
        ASSERT_FALSE(split.has_value()) << available;
        EXPECT_EQ(split.error(), tinyrpc::ErrorCode::TRUNCATED) << available;
    }

    // The whole header is enough to parse it, and then the frame waits for its body.
    const auto fixed =
        tinyrpc::codec::decode_frame_header(encoded.view().first(tinyrpc::RPC_FRAME_HEADER_SIZE));
    ASSERT_TRUE(fixed.has_value());
    EXPECT_NE(fixed->checksum, 0U);
    const auto body = tinyrpc::codec::decode_frame(
        fixed.value(), encoded.view().first(tinyrpc::RPC_FRAME_HEADER_SIZE));
    ASSERT_FALSE(body.has_value());
    EXPECT_EQ(body.error(), tinyrpc::ErrorCode::TRUNCATED);
}

TEST(FrameChecksumTest, RefusesAFrameTooShortToHoldItsOwnHeader) {
    tinyrpc::codec::FrameHeader header;
    header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
    tinyrpc::Buffer encoded;
    ASSERT_TRUE(
        tinyrpc::codec::encode_frame(header, "svc", "mth", tinyrpc::BufferView("body"), encoded)
            .has_value());
    // frame_size says 23 bytes: less than the header the decoder always reads.
    std::string squeezed = encoded.to_string();
    squeezed[16] = static_cast<char>(tinyrpc::RPC_FRAME_HEADER_SIZE - 1U);
    squeezed[17] = 0;
    squeezed[18] = 0;
    squeezed[19] = 0;
    const auto parsed =
        tinyrpc::codec::decode_frame_header(tinyrpc::BufferView(squeezed.data(), squeezed.size()));
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error(), tinyrpc::ErrorCode::MALFORMED_FRAME);
}

// Bits 0x08 and above are nobody's: the mask covers what the protocol does not define.
TEST(FrameChecksumTest, RefusesTheFlagAboveTheFlagsInUse) {
    tinyrpc::codec::FrameHeader header;
    header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
    tinyrpc::Buffer encoded;
    ASSERT_TRUE(
        tinyrpc::codec::encode_frame(header, "svc", "mth", tinyrpc::BufferView("body"), encoded)
            .has_value());
    for (const unsigned char bit : {0x08, 0x10, 0x80}) {
        std::string corrupted = encoded.to_string();
        corrupted[4] = static_cast<char>(corrupted[4] | bit);
        const auto parsed = tinyrpc::codec::decode_frame_header(
            tinyrpc::BufferView(corrupted.data(), corrupted.size()));
        ASSERT_FALSE(parsed.has_value()) << static_cast<int>(bit);
        EXPECT_EQ(parsed.error(), tinyrpc::ErrorCode::MALFORMED_FRAME);
    }
}

// A caller that writes the bytes itself seals them once the body is in place, and the result
// is a frame the decoder takes. Forgetting the step is what a peer would see as a corrupted
// link, so it is pinned here rather than assumed.
TEST(FrameChecksumTest, SealsAFrameAssembledByHand) {
    const tinyrpc::BufferView payload("body");
    const std::size_t total = tinyrpc::codec::frame_total_size(3, 3, payload.size());
    std::vector<std::uint8_t> bytes(total, 0);
    tinyrpc::codec::FrameHeader announced;
    announced.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
    announced.frame_size = static_cast<std::uint32_t>(total);
    tinyrpc::codec::encode_frame_header(announced, bytes.data());
    std::size_t offset = tinyrpc::RPC_FRAME_HEADER_SIZE;
    bytes[offset++] = 3;
    std::memcpy(bytes.data() + offset, "svc", 3);
    offset += 3;
    bytes[offset++] = 3;
    std::memcpy(bytes.data() + offset, "mth", 3);
    offset += 3;
    std::memcpy(bytes.data() + offset, payload.data(), payload.size());

    const auto unsealed =
        tinyrpc::codec::decode_frame(tinyrpc::BufferView(bytes.data(), bytes.size()));
    ASSERT_FALSE(unsealed.has_value());
    EXPECT_EQ(unsealed.error(), tinyrpc::ErrorCode::FRAME_CHECKSUM_MISMATCH);

    const auto sealed =
        tinyrpc::codec::seal_frame(tinyrpc::MutableBufferView(bytes.data(), bytes.size()));
    ASSERT_TRUE(sealed.has_value()) << tinyrpc::to_string(sealed.error());
    const auto accepted =
        tinyrpc::codec::decode_frame(tinyrpc::BufferView(bytes.data(), bytes.size()));
    ASSERT_TRUE(accepted.has_value()) << tinyrpc::to_string(accepted.error());
    EXPECT_EQ(accepted.value().payload.as_string_view(), "body");
}

TEST(FrameChecksumTest, RefusesToSealWhatItCannotSeeWhole) {
    std::vector<std::uint8_t> short_buffer(tinyrpc::RPC_FRAME_HEADER_SIZE - 1U, 0);
    EXPECT_EQ(tinyrpc::codec::seal_frame(
                  tinyrpc::MutableBufferView(short_buffer.data(), short_buffer.size()))
                  .error(),
              tinyrpc::ErrorCode::TRUNCATED);

    std::vector<std::uint8_t> bytes(tinyrpc::RPC_FRAME_HEADER_SIZE, 0);
    tinyrpc::codec::FrameHeader header;
    header.frame_size = static_cast<std::uint32_t>(tinyrpc::RPC_FRAME_HEADER_SIZE);
    tinyrpc::codec::encode_frame_header(header, bytes.data());
    header.frame_size = static_cast<std::uint32_t>(tinyrpc::RPC_FRAME_HEADER_SIZE + 4U);
    tinyrpc::codec::encode_frame_header(header, bytes.data());
    EXPECT_EQ(
        tinyrpc::codec::seal_frame(tinyrpc::MutableBufferView(bytes.data(), bytes.size())).error(),
        tinyrpc::ErrorCode::MALFORMED_FRAME);
}

}  // namespace
