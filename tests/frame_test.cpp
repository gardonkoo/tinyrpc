#include "tinyrpc/codec/frame.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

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
    ASSERT_TRUE(decoded->metadata.deadline_unix_ms.has_value());
    EXPECT_EQ(*decoded->metadata.deadline_unix_ms, 1'700'000'000'123ULL);
    ASSERT_TRUE(decoded->metadata.span_id.has_value());
    EXPECT_EQ(*decoded->metadata.span_id, 0x1122'3344'5566'7788ULL);
    ASSERT_TRUE(decoded->metadata.trace_id.has_value());
    EXPECT_EQ(*decoded->metadata.trace_id, trace_id);
    EXPECT_EQ(decoded->payload.as_string_view(), std::string_view("body"));
    EXPECT_EQ(decoded->header.frame_size, buffer.size());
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
    ASSERT_TRUE(decoded->deadline_unix_ms.has_value());
    EXPECT_EQ(*decoded->deadline_unix_ms, 1U);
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
    std::uint8_t payload[tinyrpc::RPC_PING_PAYLOAD_SIZE];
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
    ASSERT_TRUE(child.trace_id.has_value());
    EXPECT_EQ(*child.trace_id, trace);
    ASSERT_TRUE(child.span_id.has_value());
    EXPECT_EQ(*child.span_id, 9U);
    EXPECT_FALSE(child.deadline_unix_ms.has_value());
}

}  // namespace
