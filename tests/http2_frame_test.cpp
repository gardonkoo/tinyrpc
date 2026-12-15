// The HTTP/2 frame layer: nine byte headers, the frames this server builds, and the ones it
// has to read without trusting. Every builder here is checked by parsing its own output, and
// the parsers are checked against bytes written by hand.
#include "tinyrpc/http2/frame.hpp"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace {

using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::http2::apply_settings;
using tinyrpc::http2::DEFAULT_INITIAL_WINDOW_SIZE;
using tinyrpc::http2::DEFAULT_MAX_FRAME_SIZE;
using tinyrpc::http2::FLAG_ACK;
using tinyrpc::http2::FLAG_END_HEADERS;
using tinyrpc::http2::FLAG_END_STREAM;
using tinyrpc::http2::FLAG_PADDED;
using tinyrpc::http2::FLAG_PRIORITY;
using tinyrpc::http2::FRAME_HEADER_SIZE;
using tinyrpc::http2::FrameError;
using tinyrpc::http2::FrameHeader;
using tinyrpc::http2::FrameType;
using tinyrpc::http2::GoAway;
using tinyrpc::http2::has_flag;
using tinyrpc::http2::header_fragment;
using tinyrpc::http2::is_known_frame_type;
using tinyrpc::http2::make_goaway;
using tinyrpc::http2::make_ping;
using tinyrpc::http2::make_rst_stream;
using tinyrpc::http2::make_server_settings_frame;
using tinyrpc::http2::make_settings_ack;
using tinyrpc::http2::make_settings_frame;
using tinyrpc::http2::make_window_update;
using tinyrpc::http2::parse_frame_header;
using tinyrpc::http2::parse_goaway;
using tinyrpc::http2::parse_rst_stream;
using tinyrpc::http2::parse_settings;
using tinyrpc::http2::parse_window_update;
using tinyrpc::http2::PeerSettings;
using tinyrpc::http2::Setting;
using tinyrpc::http2::SETTING_ENABLE_PUSH;
using tinyrpc::http2::SETTING_HEADER_TABLE_SIZE;
using tinyrpc::http2::SETTING_INITIAL_WINDOW_SIZE;
using tinyrpc::http2::SETTING_MAX_CONCURRENT_STREAMS;
using tinyrpc::http2::SETTING_MAX_FRAME_SIZE;

// The payload of a frame built by one of the make_* helpers. A view into the frame itself,
// so a caller that keeps the bytes alive never reads a buffer that has already gone away.
BufferView payload_of(const std::string& frame) {
    return BufferView(frame).subview(FRAME_HEADER_SIZE);
}

std::string settings_payload(std::initializer_list<Setting> settings) {
    const std::string frame = make_settings_frame(std::vector<Setting>(settings), 0);
    return std::string(payload_of(frame).as_string_view());
}

TEST(Http2FrameTest, ReadsTheNineByteHeader) {
    std::string frame;
    tinyrpc::http2::append_frame(frame, FrameType::Headers, FLAG_END_HEADERS | FLAG_END_STREAM, 3,
                                 "abc");
    const auto header = parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header.value().length, 3U);
    EXPECT_EQ(header.value().type, FrameType::Headers);
    EXPECT_EQ(header.value().stream_id, 3U);
    EXPECT_TRUE(has_flag(header.value(), FLAG_END_HEADERS));
    EXPECT_TRUE(has_flag(header.value(), FLAG_END_STREAM));
    EXPECT_FALSE(has_flag(header.value(), FLAG_PADDED));
}

TEST(Http2FrameTest, WaitsForTheRestOfATruncatedHeader) {
    const std::string too_short(FRAME_HEADER_SIZE - 1, '\0');
    const auto header = parse_frame_header(BufferView(too_short));
    ASSERT_FALSE(header.has_value());
    EXPECT_EQ(header.error(), ErrorCode::TRUNCATED);
}

TEST(Http2FrameTest, IgnoresTheReservedBitOfTheStreamId) {
    std::array<std::uint8_t, FRAME_HEADER_SIZE> bytes{};
    bytes[3] = static_cast<std::uint8_t>(FrameType::Data);
    bytes[5] = 0x80;  // the R bit
    bytes[8] = 0x05;
    const auto header = parse_frame_header(BufferView(bytes.data(), bytes.size()));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header.value().stream_id, 5U);
}

TEST(Http2FrameTest, ZeroPaddingBecomesTheHighBytesOfTheLength) {
    // A length of 0x010000 is three bytes; a parser that read it as little endian would see 1.
    std::array<std::uint8_t, FRAME_HEADER_SIZE> bytes{};
    bytes[0] = 0x01;
    bytes[3] = static_cast<std::uint8_t>(FrameType::Data);
    const auto header = parse_frame_header(BufferView(bytes.data(), bytes.size()));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header.value().length, 0x010000U);
}

TEST(Http2FrameTest, RecognisesTheFrameTypesItImplements) {
    EXPECT_TRUE(is_known_frame_type(FrameType::Settings));
    EXPECT_TRUE(is_known_frame_type(FrameType::Continuation));
    EXPECT_FALSE(is_known_frame_type(static_cast<FrameType>(0x42)));
}

TEST(Http2FrameTest, ServerSettingsAreFiveEntriesAPeerCanRead) {
    const std::string frame = make_server_settings_frame();
    const auto header = parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header.value().type, FrameType::Settings);
    EXPECT_EQ(header.value().stream_id, 0U);
    EXPECT_FALSE(has_flag(header.value(), FLAG_ACK));

    const auto settings = parse_settings(BufferView(payload_of(frame)));
    ASSERT_TRUE(settings.has_value());
    ASSERT_EQ(settings.value().size(), 5U);
    std::uint32_t push = 1;
    std::uint32_t max_frame = 0;
    for (const Setting& setting : settings.value()) {
        if (setting.id == SETTING_ENABLE_PUSH) {
            push = setting.value;
        }
        if (setting.id == SETTING_MAX_FRAME_SIZE) {
            max_frame = setting.value;
        }
    }
    EXPECT_EQ(push, 0U) << "server push is never used by gRPC and must be refused";
    EXPECT_EQ(max_frame, DEFAULT_MAX_FRAME_SIZE);
}

TEST(Http2FrameTest, SettingsAckIsEmpty) {
    const std::string frame = make_settings_ack();
    const auto header = parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header.value().type, FrameType::Settings);
    EXPECT_TRUE(has_flag(header.value(), FLAG_ACK));
    EXPECT_EQ(header.value().length, 0U);
    EXPECT_EQ(frame.size(), FRAME_HEADER_SIZE);
}

TEST(Http2FrameTest, FoldsSettingsIntoWhatThePeerAllows) {
    PeerSettings peer;
    const std::string payload = settings_payload({{SETTING_HEADER_TABLE_SIZE, 8192},
                                                  {SETTING_MAX_FRAME_SIZE, 32768},
                                                  {SETTING_INITIAL_WINDOW_SIZE, 100000},
                                                  {SETTING_MAX_CONCURRENT_STREAMS, 7}});
    ASSERT_TRUE(apply_settings(BufferView(payload), peer).has_value());
    EXPECT_EQ(peer.header_table_size, 8192U);
    EXPECT_EQ(peer.max_frame_size, 32768U);
    EXPECT_EQ(peer.initial_window_size, 100000U);
    EXPECT_EQ(peer.max_concurrent_streams, 7U);
}

TEST(Http2FrameTest, RefusesASettingsPayloadThatIsNotWholeEntries) {
    const std::string payload(7, '\0');
    const auto settings = parse_settings(BufferView(payload));
    ASSERT_FALSE(settings.has_value());
    EXPECT_EQ(settings.error(), ErrorCode::HTTP2_MALFORMED_FRAME);
}

TEST(Http2FrameTest, RefusesAMaxFrameSizeOutsideItsRange) {
    PeerSettings peer;
    auto payload = settings_payload({{SETTING_MAX_FRAME_SIZE, 1024}});
    auto applied = apply_settings(BufferView(payload), peer);
    ASSERT_FALSE(applied.has_value());
    EXPECT_EQ(applied.error(), ErrorCode::HTTP2_PROTOCOL_ERROR);

    payload = settings_payload({{SETTING_MAX_FRAME_SIZE, 16'777'216}});
    applied = apply_settings(BufferView(payload), peer);
    ASSERT_FALSE(applied.has_value());
    EXPECT_EQ(applied.error(), ErrorCode::HTTP2_PROTOCOL_ERROR);
}

TEST(Http2FrameTest, RefusesAnInitialWindowAboveTheLimit) {
    PeerSettings peer;
    const auto payload = settings_payload({{SETTING_INITIAL_WINDOW_SIZE, 0x80000000U}});
    const auto applied = apply_settings(BufferView(payload), peer);
    ASSERT_FALSE(applied.has_value());
    EXPECT_EQ(applied.error(), ErrorCode::HTTP2_PROTOCOL_ERROR);
}

TEST(Http2FrameTest, RefusesEnablePushAboveOne) {
    PeerSettings peer;
    const auto payload = settings_payload({{SETTING_ENABLE_PUSH, 2}});
    const auto applied = apply_settings(BufferView(payload), peer);
    ASSERT_FALSE(applied.has_value());
    EXPECT_EQ(applied.error(), ErrorCode::HTTP2_PROTOCOL_ERROR);
}

TEST(Http2FrameTest, LeavesSettingsItDoesNotActOnAlone) {
    PeerSettings peer;
    const auto payload = settings_payload({{0x99, 12345}});
    ASSERT_TRUE(apply_settings(BufferView(payload), peer).has_value());
    EXPECT_EQ(peer.max_frame_size, DEFAULT_MAX_FRAME_SIZE);
    EXPECT_EQ(peer.initial_window_size, DEFAULT_INITIAL_WINDOW_SIZE);
}

TEST(Http2FrameTest, SendsAndReadsAWindowUpdate) {
    const std::string frame = make_window_update(3, 1000);
    const auto header = parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header.value().type, FrameType::WindowUpdate);
    EXPECT_EQ(header.value().stream_id, 3U);
    const auto increment = parse_window_update(BufferView(payload_of(frame)));
    ASSERT_TRUE(increment.has_value());
    EXPECT_EQ(increment.value(), 1000U);
}

TEST(Http2FrameTest, RefusesAWindowUpdateThatSaysNothing) {
    const std::string zero(4, '\0');
    const auto increment = parse_window_update(BufferView(zero));
    ASSERT_FALSE(increment.has_value());
    EXPECT_EQ(increment.error(), ErrorCode::HTTP2_PROTOCOL_ERROR);

    const std::string short_payload(3, '\0');
    const auto truncated = parse_window_update(BufferView(short_payload));
    ASSERT_FALSE(truncated.has_value());
    EXPECT_EQ(truncated.error(), ErrorCode::HTTP2_MALFORMED_FRAME);
}

TEST(Http2FrameTest, SendsAndReadsTheReasonAStreamWasReset) {
    const std::string frame = make_rst_stream(5, FrameError::Cancel);
    const auto header = parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header.value().type, FrameType::RstStream);
    EXPECT_EQ(header.value().stream_id, 5U);
    const auto error = parse_rst_stream(BufferView(payload_of(frame)));
    ASSERT_TRUE(error.has_value());
    EXPECT_EQ(error.value(), FrameError::Cancel);

    const std::string short_payload(2, '\0');
    EXPECT_FALSE(parse_rst_stream(BufferView(short_payload)).has_value());
}

TEST(Http2FrameTest, PingEchoesItsEightBytes) {
    const std::array<std::uint8_t, 8> bytes{1, 2, 3, 4, 5, 6, 7, 8};
    const std::string frame = make_ping(false, bytes);
    const auto header = parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header.value().type, FrameType::Ping);
    EXPECT_FALSE(has_flag(header.value(), FLAG_ACK));
    EXPECT_EQ(payload_of(frame).as_string_view(),
              std::string("\x01\x02\x03\x04\x05\x06\x07\x08", 8));

    const auto ack = parse_frame_header(BufferView(make_ping(true, bytes)));
    ASSERT_TRUE(ack.has_value());
    EXPECT_TRUE(has_flag(ack.value(), FLAG_ACK));
}

TEST(Http2FrameTest, GoAwayCarriesTheLastStreamTheReasonAndTheText) {
    const std::string frame = make_goaway(7, FrameError::Protocol, "bad preface");
    const auto header = parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header.value().type, FrameType::GoAway);
    EXPECT_EQ(header.value().stream_id, 0U);
    const auto parsed = parse_goaway(BufferView(payload_of(frame)));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed.value().last_stream_id, 7U);
    EXPECT_EQ(parsed.value().error, FrameError::Protocol);
    EXPECT_EQ(parsed.value().debug, "bad preface");
}

TEST(Http2FrameTest, GoAwayDebugTextIsCapped) {
    const std::string frame = make_goaway(1, FrameError::NoError, std::string(400, 'x'));
    const auto parsed = parse_goaway(BufferView(payload_of(frame)));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed.value().debug.size(), 256U);
}

TEST(Http2FrameTest, GoAwayWithoutItsEightBytePrefixIsMalformed) {
    const std::string short_payload(7, '\0');
    const auto parsed = parse_goaway(BufferView(short_payload));
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error(), ErrorCode::HTTP2_MALFORMED_FRAME);
}

TEST(Http2FrameTest, AHeaderFragmentLosesItsPadding) {
    std::string frame;
    // One padding length byte, three bytes of block, two bytes of padding.
    tinyrpc::http2::append_frame(frame, FrameType::Headers, FLAG_PADDED, 1,
                                 std::string("\x02"
                                             "abc"
                                             "\0\0",
                                             6));
    const auto header = parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    const auto fragment = header_fragment(header.value(), BufferView(payload_of(frame)));
    ASSERT_TRUE(fragment.has_value());
    EXPECT_EQ(fragment.value().bytes.as_string_view(), "abc");
}

TEST(Http2FrameTest, AHeaderFragmentRefusesPaddingLongerThanTheFrame) {
    std::string frame;
    tinyrpc::http2::append_frame(frame, FrameType::Headers, FLAG_PADDED, 1,
                                 std::string("\x09"
                                             "abc",
                                             4));
    const auto header = parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    const auto fragment = header_fragment(header.value(), BufferView(payload_of(frame)));
    ASSERT_FALSE(fragment.has_value());
    EXPECT_EQ(fragment.error(), ErrorCode::HTTP2_MALFORMED_FRAME);
}

TEST(Http2FrameTest, AHeaderFragmentLosesItsPriorityBlock) {
    std::string frame;
    tinyrpc::http2::append_frame(frame, FrameType::Headers, FLAG_PRIORITY, 1,
                                 std::string("\0\0\0\0\x0f"
                                             "xyz",
                                             8));
    const auto header = parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    const auto fragment = header_fragment(header.value(), BufferView(payload_of(frame)));
    ASSERT_TRUE(fragment.has_value());
    EXPECT_EQ(fragment.value().bytes.as_string_view(), "xyz");
}

TEST(Http2FrameTest, AContinuationFragmentKeepsPriorityBytesAgain) {
    // PRIORITY only means something on HEADERS; the same bit on CONTINUATION must not eat
    // five bytes of the header block.
    std::string frame;
    tinyrpc::http2::append_frame(frame, FrameType::Continuation, FLAG_PRIORITY, 1, "abcde");
    const auto header = parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    const auto fragment = header_fragment(header.value(), BufferView(payload_of(frame)));
    ASSERT_TRUE(fragment.has_value());
    EXPECT_EQ(fragment.value().bytes.as_string_view(), "abcde");
}

}  // namespace