// The HTTP/2 frame layer: nine byte headers, the frames this server builds, and the ones it
// has to read without trusting. Every builder here is checked by parsing its own output, and
// the parsers are checked against bytes written by hand.
#include "tinyrpc/http2/internal/frame.hpp"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace {

using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::http2::Setting;
using ::tinyrpc::http2::internal::apply_settings;
using ::tinyrpc::http2::internal::data_payload;
using ::tinyrpc::http2::internal::DEFAULT_INITIAL_WINDOW_SIZE;
using ::tinyrpc::http2::internal::DEFAULT_MAX_FRAME_SIZE;
using ::tinyrpc::http2::internal::FLAG_ACK;
using ::tinyrpc::http2::internal::FLAG_END_HEADERS;
using ::tinyrpc::http2::internal::FLAG_END_STREAM;
using ::tinyrpc::http2::internal::FLAG_PADDED;
using ::tinyrpc::http2::internal::FLAG_PRIORITY;
using ::tinyrpc::http2::internal::FRAME_HEADER_SIZE;
using ::tinyrpc::http2::internal::FrameError;
using ::tinyrpc::http2::internal::FrameHeader;
using ::tinyrpc::http2::internal::FrameType;
using ::tinyrpc::http2::internal::GoAway;
using ::tinyrpc::http2::internal::has_flag;
using ::tinyrpc::http2::internal::header_fragment;
using ::tinyrpc::http2::internal::is_known_frame_type;
using ::tinyrpc::http2::internal::make_goaway;
using ::tinyrpc::http2::internal::make_ping;
using ::tinyrpc::http2::internal::make_rst_stream;
using ::tinyrpc::http2::internal::make_server_settings_frame;
using ::tinyrpc::http2::internal::make_settings_ack;
using ::tinyrpc::http2::internal::make_settings_frame;
using ::tinyrpc::http2::internal::make_window_update;
using ::tinyrpc::http2::internal::parse_frame_header;
using ::tinyrpc::http2::internal::parse_goaway;
using ::tinyrpc::http2::internal::parse_priority_fields;
using ::tinyrpc::http2::internal::parse_rst_stream;
using ::tinyrpc::http2::internal::parse_settings;
using ::tinyrpc::http2::internal::parse_window_update;
using ::tinyrpc::http2::internal::PeerSettings;
using ::tinyrpc::http2::internal::SETTING_ENABLE_PUSH;
using ::tinyrpc::http2::internal::SETTING_HEADER_TABLE_SIZE;
using ::tinyrpc::http2::internal::SETTING_INITIAL_WINDOW_SIZE;
using ::tinyrpc::http2::internal::SETTING_MAX_CONCURRENT_STREAMS;
using ::tinyrpc::http2::internal::SETTING_MAX_FRAME_SIZE;

// The payload of a frame built by one of the make_* helpers. A view into the frame itself,
// so a caller that keeps the bytes alive never reads a buffer that has already gone away.
BufferView payload_of(const std::string& frame) {
    return BufferView(frame).subview(::tinyrpc::http2::internal::FRAME_HEADER_SIZE);
}

std::string settings_payload(std::initializer_list<Setting> settings) {
    const std::string frame =
        ::tinyrpc::http2::internal::make_settings_frame(std::vector<Setting>(settings), 0);
    return std::string(payload_of(frame).as_string_view());
}

TEST(Http2FrameTest, ReadsTheNineByteHeader) {
    std::string frame;
    ::tinyrpc::http2::internal::append_frame(
        frame, ::tinyrpc::http2::internal::FrameType::Headers,
        ::tinyrpc::http2::internal::FLAG_END_HEADERS | ::tinyrpc::http2::internal::FLAG_END_STREAM,
        3, "abc");
    const auto header = ::tinyrpc::http2::internal::parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header.value().length, 3U);
    EXPECT_EQ(header.value().type, ::tinyrpc::http2::internal::FrameType::Headers);
    EXPECT_EQ(header.value().stream_id, 3U);
    EXPECT_TRUE(::tinyrpc::http2::internal::has_flag(header.value(),
                                                     ::tinyrpc::http2::internal::FLAG_END_HEADERS));
    EXPECT_TRUE(::tinyrpc::http2::internal::has_flag(header.value(),
                                                     ::tinyrpc::http2::internal::FLAG_END_STREAM));
    EXPECT_FALSE(::tinyrpc::http2::internal::has_flag(header.value(),
                                                      ::tinyrpc::http2::internal::FLAG_PADDED));
}

TEST(Http2FrameTest, WaitsForTheRestOfATruncatedHeader) {
    const std::string too_short(::tinyrpc::http2::internal::FRAME_HEADER_SIZE - 1, '\0');
    const auto header = ::tinyrpc::http2::internal::parse_frame_header(BufferView(too_short));
    ASSERT_FALSE(header.has_value());
    EXPECT_EQ(header.error(), ErrorCode::TRUNCATED);
}

TEST(Http2FrameTest, IgnoresTheReservedBitOfTheStreamId) {
    std::array<std::uint8_t, ::tinyrpc::http2::internal::FRAME_HEADER_SIZE> bytes{};
    bytes[3] = static_cast<std::uint8_t>(::tinyrpc::http2::internal::FrameType::Data);
    bytes[5] = 0x80;  // the R bit
    bytes[8] = 0x05;
    const auto header =
        ::tinyrpc::http2::internal::parse_frame_header(BufferView(bytes.data(), bytes.size()));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header.value().stream_id, 5U);
}

TEST(Http2FrameTest, ZeroPaddingBecomesTheHighBytesOfTheLength) {
    // A length of 0x010000 is three bytes; a parser that read it as little endian would see 1.
    std::array<std::uint8_t, ::tinyrpc::http2::internal::FRAME_HEADER_SIZE> bytes{};
    bytes[0] = 0x01;
    bytes[3] = static_cast<std::uint8_t>(::tinyrpc::http2::internal::FrameType::Data);
    const auto header =
        ::tinyrpc::http2::internal::parse_frame_header(BufferView(bytes.data(), bytes.size()));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header.value().length, 0x010000U);
}

TEST(Http2FrameTest, RecognisesTheFrameTypesItImplements) {
    EXPECT_TRUE(::tinyrpc::http2::internal::is_known_frame_type(
        ::tinyrpc::http2::internal::FrameType::Settings));
    EXPECT_TRUE(::tinyrpc::http2::internal::is_known_frame_type(
        ::tinyrpc::http2::internal::FrameType::Continuation));
    EXPECT_FALSE(::tinyrpc::http2::internal::is_known_frame_type(
        static_cast<::tinyrpc::http2::internal::FrameType>(0x42)));
}

TEST(Http2FrameTest, ServerSettingsAreFiveEntriesAPeerCanRead) {
    const std::string frame = ::tinyrpc::http2::internal::make_server_settings_frame();
    const auto header = ::tinyrpc::http2::internal::parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header.value().type, ::tinyrpc::http2::internal::FrameType::Settings);
    EXPECT_EQ(header.value().stream_id, 0U);
    EXPECT_FALSE(
        ::tinyrpc::http2::internal::has_flag(header.value(), ::tinyrpc::http2::internal::FLAG_ACK));

    const auto settings = ::tinyrpc::http2::internal::parse_settings(BufferView(payload_of(frame)));
    ASSERT_TRUE(settings.has_value());
    ASSERT_EQ(settings.value().size(), 5U);
    std::uint32_t push = 1;
    std::uint32_t max_frame = 0;
    for (const Setting& setting : settings.value()) {
        if (setting.id == ::tinyrpc::http2::internal::SETTING_ENABLE_PUSH) {
            push = setting.value;
        }
        if (setting.id == ::tinyrpc::http2::internal::SETTING_MAX_FRAME_SIZE) {
            max_frame = setting.value;
        }
    }
    EXPECT_EQ(push, 0U) << "server push is never used by gRPC and must be refused";
    EXPECT_EQ(max_frame, ::tinyrpc::http2::internal::DEFAULT_MAX_FRAME_SIZE);
}

TEST(Http2FrameTest, ServerSettingsAdvertiseAConfiguredInitialWindow) {
    const std::string frame = ::tinyrpc::http2::internal::make_server_settings_frame(4096U);
    const auto header = ::tinyrpc::http2::internal::parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header.value().type, ::tinyrpc::http2::internal::FrameType::Settings);
    const auto settings = ::tinyrpc::http2::internal::parse_settings(BufferView(payload_of(frame)));
    ASSERT_TRUE(settings.has_value());
    ASSERT_EQ(settings.value().size(), 6U) << "the five always sent plus the configured window";
    std::uint32_t initial_window = 0;
    for (const Setting& setting : settings.value()) {
        if (setting.id == ::tinyrpc::http2::internal::SETTING_INITIAL_WINDOW_SIZE) {
            initial_window = setting.value;
        }
    }
    EXPECT_EQ(initial_window, 4096U);
}

TEST(Http2FrameTest, SettingsAckIsEmpty) {
    const std::string frame = ::tinyrpc::http2::internal::make_settings_ack();
    const auto header = ::tinyrpc::http2::internal::parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header.value().type, ::tinyrpc::http2::internal::FrameType::Settings);
    EXPECT_TRUE(
        ::tinyrpc::http2::internal::has_flag(header.value(), ::tinyrpc::http2::internal::FLAG_ACK));
    EXPECT_EQ(header.value().length, 0U);
    EXPECT_EQ(frame.size(), ::tinyrpc::http2::internal::FRAME_HEADER_SIZE);
}

TEST(Http2FrameTest, FoldsSettingsIntoWhatThePeerAllows) {
    ::tinyrpc::http2::internal::PeerSettings peer;
    const std::string payload =
        settings_payload({{::tinyrpc::http2::internal::SETTING_HEADER_TABLE_SIZE, 8192},
                          {::tinyrpc::http2::internal::SETTING_MAX_FRAME_SIZE, 32768},
                          {::tinyrpc::http2::internal::SETTING_INITIAL_WINDOW_SIZE, 100000},
                          {::tinyrpc::http2::internal::SETTING_MAX_CONCURRENT_STREAMS, 7}});
    ASSERT_TRUE(::tinyrpc::http2::internal::apply_settings(BufferView(payload), peer).has_value());
    EXPECT_EQ(peer.header_table_size, 8192U);
    EXPECT_EQ(peer.max_frame_size, 32768U);
    EXPECT_EQ(peer.initial_window_size, 100000U);
    EXPECT_EQ(peer.max_concurrent_streams, 7U);
}

TEST(Http2FrameTest, RefusesASettingsPayloadThatIsNotWholeEntries) {
    const std::string payload(7, '\0');
    const auto settings = ::tinyrpc::http2::internal::parse_settings(BufferView(payload));
    ASSERT_FALSE(settings.has_value());
    EXPECT_EQ(settings.error(), ErrorCode::HTTP2_MALFORMED_FRAME);
}

TEST(Http2FrameTest, RefusesAMaxFrameSizeOutsideItsRange) {
    ::tinyrpc::http2::internal::PeerSettings peer;
    auto payload = settings_payload({{::tinyrpc::http2::internal::SETTING_MAX_FRAME_SIZE, 1024}});
    auto applied = ::tinyrpc::http2::internal::apply_settings(BufferView(payload), peer);
    ASSERT_FALSE(applied.has_value());
    EXPECT_EQ(applied.error(), ErrorCode::HTTP2_PROTOCOL_ERROR);

    payload = settings_payload({{::tinyrpc::http2::internal::SETTING_MAX_FRAME_SIZE, 16'777'216}});
    applied = ::tinyrpc::http2::internal::apply_settings(BufferView(payload), peer);
    ASSERT_FALSE(applied.has_value());
    EXPECT_EQ(applied.error(), ErrorCode::HTTP2_PROTOCOL_ERROR);
}

TEST(Http2FrameTest, RefusesAnInitialWindowAboveTheLimit) {
    ::tinyrpc::http2::internal::PeerSettings peer;
    const auto payload =
        settings_payload({{::tinyrpc::http2::internal::SETTING_INITIAL_WINDOW_SIZE, 0x80000000U}});
    const auto applied = ::tinyrpc::http2::internal::apply_settings(BufferView(payload), peer);
    ASSERT_FALSE(applied.has_value());
    EXPECT_EQ(applied.error(), ErrorCode::HTTP2_PROTOCOL_ERROR);
}

TEST(Http2FrameTest, RefusesEnablePushAboveOne) {
    ::tinyrpc::http2::internal::PeerSettings peer;
    const auto payload = settings_payload({{::tinyrpc::http2::internal::SETTING_ENABLE_PUSH, 2}});
    const auto applied = ::tinyrpc::http2::internal::apply_settings(BufferView(payload), peer);
    ASSERT_FALSE(applied.has_value());
    EXPECT_EQ(applied.error(), ErrorCode::HTTP2_PROTOCOL_ERROR);
}

TEST(Http2FrameTest, LeavesSettingsItDoesNotActOnAlone) {
    ::tinyrpc::http2::internal::PeerSettings peer;
    const auto payload = settings_payload({{0x99, 12345}});
    ASSERT_TRUE(::tinyrpc::http2::internal::apply_settings(BufferView(payload), peer).has_value());
    EXPECT_EQ(peer.max_frame_size, ::tinyrpc::http2::internal::DEFAULT_MAX_FRAME_SIZE);
    EXPECT_EQ(peer.initial_window_size, ::tinyrpc::http2::internal::DEFAULT_INITIAL_WINDOW_SIZE);
}

TEST(Http2FrameTest, SendsAndReadsAWindowUpdate) {
    const std::string frame = ::tinyrpc::http2::internal::make_window_update(3, 1000);
    const auto header = ::tinyrpc::http2::internal::parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header.value().type, ::tinyrpc::http2::internal::FrameType::WindowUpdate);
    EXPECT_EQ(header.value().stream_id, 3U);
    const auto increment =
        ::tinyrpc::http2::internal::parse_window_update(BufferView(payload_of(frame)));
    ASSERT_TRUE(increment.has_value());
    EXPECT_EQ(increment.value(), 1000U);
}

TEST(Http2FrameTest, RefusesAWindowUpdateThatSaysNothing) {
    const std::string zero(4, '\0');
    const auto increment = ::tinyrpc::http2::internal::parse_window_update(BufferView(zero));
    ASSERT_FALSE(increment.has_value());
    EXPECT_EQ(increment.error(), ErrorCode::HTTP2_PROTOCOL_ERROR);

    const std::string short_payload(3, '\0');
    const auto truncated =
        ::tinyrpc::http2::internal::parse_window_update(BufferView(short_payload));
    ASSERT_FALSE(truncated.has_value());
    EXPECT_EQ(truncated.error(), ErrorCode::HTTP2_MALFORMED_FRAME);
}

TEST(Http2FrameTest, SendsAndReadsTheReasonAStreamWasReset) {
    const std::string frame = ::tinyrpc::http2::internal::make_rst_stream(
        5, ::tinyrpc::http2::internal::FrameError::Cancel);
    const auto header = ::tinyrpc::http2::internal::parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header.value().type, ::tinyrpc::http2::internal::FrameType::RstStream);
    EXPECT_EQ(header.value().stream_id, 5U);
    const auto error = ::tinyrpc::http2::internal::parse_rst_stream(BufferView(payload_of(frame)));
    ASSERT_TRUE(error.has_value());
    EXPECT_EQ(error.value(), ::tinyrpc::http2::internal::FrameError::Cancel);

    const std::string short_payload(2, '\0');
    EXPECT_FALSE(
        ::tinyrpc::http2::internal::parse_rst_stream(BufferView(short_payload)).has_value());
}

TEST(Http2FrameTest, PingEchoesItsEightBytes) {
    const std::array<std::uint8_t, 8> bytes{1, 2, 3, 4, 5, 6, 7, 8};
    const std::string frame = ::tinyrpc::http2::internal::make_ping(false, bytes);
    const auto header = ::tinyrpc::http2::internal::parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header.value().type, ::tinyrpc::http2::internal::FrameType::Ping);
    EXPECT_FALSE(
        ::tinyrpc::http2::internal::has_flag(header.value(), ::tinyrpc::http2::internal::FLAG_ACK));
    EXPECT_EQ(payload_of(frame).as_string_view(),
              std::string("\x01\x02\x03\x04\x05\x06\x07\x08", 8));

    const auto ack = ::tinyrpc::http2::internal::parse_frame_header(
        BufferView(::tinyrpc::http2::internal::make_ping(true, bytes)));
    ASSERT_TRUE(ack.has_value());
    EXPECT_TRUE(
        ::tinyrpc::http2::internal::has_flag(ack.value(), ::tinyrpc::http2::internal::FLAG_ACK));
}

TEST(Http2FrameTest, GoAwayCarriesTheLastStreamTheReasonAndTheText) {
    const std::string frame = ::tinyrpc::http2::internal::make_goaway(
        7, ::tinyrpc::http2::internal::FrameError::Protocol, "bad preface");
    const auto header = ::tinyrpc::http2::internal::parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header.value().type, ::tinyrpc::http2::internal::FrameType::GoAway);
    EXPECT_EQ(header.value().stream_id, 0U);
    const auto parsed = ::tinyrpc::http2::internal::parse_goaway(BufferView(payload_of(frame)));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed.value().last_stream_id, 7U);
    EXPECT_EQ(parsed.value().error, ::tinyrpc::http2::internal::FrameError::Protocol);
    EXPECT_EQ(parsed.value().debug, "bad preface");
}

TEST(Http2FrameTest, GoAwayDebugTextIsCapped) {
    const std::string frame = ::tinyrpc::http2::internal::make_goaway(
        1, ::tinyrpc::http2::internal::FrameError::NoError, std::string(400, 'x'));
    const auto parsed = ::tinyrpc::http2::internal::parse_goaway(BufferView(payload_of(frame)));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed.value().debug.size(), 256U);
}

TEST(Http2FrameTest, GoAwayWithoutItsEightBytePrefixIsMalformed) {
    const std::string short_payload(7, '\0');
    const auto parsed = ::tinyrpc::http2::internal::parse_goaway(BufferView(short_payload));
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error(), ErrorCode::HTTP2_MALFORMED_FRAME);
}

TEST(Http2FrameTest, AHeaderFragmentLosesItsPadding) {
    std::string frame;
    // One padding length byte, three bytes of block, two bytes of padding.
    ::tinyrpc::http2::internal::append_frame(frame, ::tinyrpc::http2::internal::FrameType::Headers,
                                             ::tinyrpc::http2::internal::FLAG_PADDED, 1,
                                             std::string("\x02"
                                                         "abc"
                                                         "\0\0",
                                                         6));
    const auto header = ::tinyrpc::http2::internal::parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    const auto fragment =
        ::tinyrpc::http2::internal::header_fragment(header.value(), BufferView(payload_of(frame)));
    ASSERT_TRUE(fragment.has_value());
    EXPECT_EQ(fragment.value().bytes.as_string_view(), "abc");
}

TEST(Http2FrameTest, AHeaderFragmentRefusesPaddingLongerThanTheFrame) {
    std::string frame;
    ::tinyrpc::http2::internal::append_frame(frame, ::tinyrpc::http2::internal::FrameType::Headers,
                                             ::tinyrpc::http2::internal::FLAG_PADDED, 1,
                                             std::string("\x09"
                                                         "abc",
                                                         4));
    const auto header = ::tinyrpc::http2::internal::parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    const auto fragment =
        ::tinyrpc::http2::internal::header_fragment(header.value(), BufferView(payload_of(frame)));
    ASSERT_FALSE(fragment.has_value());
    EXPECT_EQ(fragment.error(), ErrorCode::HTTP2_MALFORMED_FRAME);
}

TEST(Http2FrameTest, AHeaderFragmentLosesItsPriorityBlock) {
    std::string frame;
    ::tinyrpc::http2::internal::append_frame(frame, ::tinyrpc::http2::internal::FrameType::Headers,
                                             ::tinyrpc::http2::internal::FLAG_PRIORITY, 1,
                                             std::string("\0\0\0\0\x0f"
                                                         "xyz",
                                                         8));
    const auto header = ::tinyrpc::http2::internal::parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    const auto fragment =
        ::tinyrpc::http2::internal::header_fragment(header.value(), BufferView(payload_of(frame)));
    ASSERT_TRUE(fragment.has_value());
    EXPECT_EQ(fragment.value().bytes.as_string_view(), "xyz");
}

TEST(Http2FrameTest, AContinuationFragmentKeepsPriorityBytesAgain) {
    // PRIORITY only means something on HEADERS; the same bit on CONTINUATION must not eat
    // five bytes of the header block.
    std::string frame;
    ::tinyrpc::http2::internal::append_frame(frame,
                                             ::tinyrpc::http2::internal::FrameType::Continuation,
                                             ::tinyrpc::http2::internal::FLAG_PRIORITY, 1, "abcde");
    const auto header = ::tinyrpc::http2::internal::parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    const auto fragment =
        ::tinyrpc::http2::internal::header_fragment(header.value(), BufferView(payload_of(frame)));
    ASSERT_TRUE(fragment.has_value());
    EXPECT_EQ(fragment.value().bytes.as_string_view(), "abcde");
}

TEST(Http2FrameTest, AContinuationFragmentIgnoresThePaddedFlag) {
    // PADDED is defined for HEADERS and DATA only (RFC 9113 section 6.10). On a
    // CONTINUATION the bit is an undefined flag, which section 4.1 says to ignore; reading
    // the first byte as a padding length would eat HPACK bytes.
    std::string frame;
    ::tinyrpc::http2::internal::append_frame(
        frame, ::tinyrpc::http2::internal::FrameType::Continuation,
        ::tinyrpc::http2::internal::FLAG_END_HEADERS | ::tinyrpc::http2::internal::FLAG_PADDED, 1,
        std::string("\x02"
                    "abc",
                    4));
    const auto header = ::tinyrpc::http2::internal::parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    const auto fragment =
        ::tinyrpc::http2::internal::header_fragment(header.value(), BufferView(payload_of(frame)));
    ASSERT_TRUE(fragment.has_value());
    EXPECT_EQ(fragment.value().bytes.size(), 4U);
    EXPECT_EQ(fragment.value().bytes.data()[0], 0x02U);
    EXPECT_EQ(fragment.value().bytes.subview(1).as_string_view(), "abc");
    EXPECT_FALSE(fragment.value().has_priority);
}

TEST(Http2FrameTest, ADataFragmentLosesItsPadding) {
    std::string frame;
    // One padding length byte, four bytes of body, three bytes of padding.
    ::tinyrpc::http2::internal::append_frame(frame, ::tinyrpc::http2::internal::FrameType::Data,
                                             ::tinyrpc::http2::internal::FLAG_PADDED, 1,
                                             std::string("\x03"
                                                         "abcd"
                                                         "\0\0\0",
                                                         8));
    const auto header = ::tinyrpc::http2::internal::parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    const auto payload =
        ::tinyrpc::http2::internal::data_payload(header.value(), BufferView(payload_of(frame)));
    ASSERT_TRUE(payload.has_value());
    EXPECT_EQ(payload.value().data.as_string_view(), "abcd");
}

TEST(Http2FrameTest, ADataFragmentKeepsEveryByteWhenTheFlagIsClear) {
    // Without PADDED the first byte is body, whatever its value.
    std::string frame;
    ::tinyrpc::http2::internal::append_frame(frame, ::tinyrpc::http2::internal::FrameType::Data, 0,
                                             1,
                                             std::string("\x03"
                                                         "abcd",
                                                         5));
    const auto header = ::tinyrpc::http2::internal::parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    const auto payload =
        ::tinyrpc::http2::internal::data_payload(header.value(), BufferView(payload_of(frame)));
    ASSERT_TRUE(payload.has_value());
    EXPECT_EQ(payload.value().data.size(), 5U);
    EXPECT_EQ(payload.value().data.data()[0], 0x03U);
}

TEST(Http2FrameTest, ADataFragmentRefusesPaddingLongerThanTheFrame) {
    std::string frame;
    // The padding length byte says nine, with three bytes left behind it.
    ::tinyrpc::http2::internal::append_frame(frame, ::tinyrpc::http2::internal::FrameType::Data,
                                             ::tinyrpc::http2::internal::FLAG_PADDED, 1,
                                             std::string("\x09"
                                                         "abc",
                                                         4));
    const auto header = ::tinyrpc::http2::internal::parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    const auto payload =
        ::tinyrpc::http2::internal::data_payload(header.value(), BufferView(payload_of(frame)));
    ASSERT_FALSE(payload.has_value());
    EXPECT_EQ(payload.error(), ErrorCode::HTTP2_MALFORMED_FRAME);
}

TEST(Http2FrameTest, APriorityBlockCarriesItsDependencyExclusiveBitAndWeight) {
    // Exclusive set, dependency on stream 2, weight 17.
    const std::string exclusive("\x80\x00\x00\x02\x11", 5);
    const auto fields = ::tinyrpc::http2::internal::parse_priority_fields(BufferView(exclusive));
    ASSERT_TRUE(fields.has_value());
    EXPECT_TRUE(fields.value().exclusive);
    EXPECT_EQ(fields.value().stream_dependency, 2U);
    EXPECT_EQ(fields.value().weight, 0x11U);

    // No exclusive bit, dependency on stream 1, and the high bit of the dependency is the
    // exclusive flag rather than part of the identifier.
    const std::string plain("\x00\x00\x00\x01\x00", 5);
    const auto unflagged = ::tinyrpc::http2::internal::parse_priority_fields(BufferView(plain));
    ASSERT_TRUE(unflagged.has_value());
    EXPECT_FALSE(unflagged.value().exclusive);
    EXPECT_EQ(unflagged.value().stream_dependency, 1U);
    EXPECT_EQ(unflagged.value().weight, 0U);

    const std::string short_block("\x00\x00\x00\x01", 4);
    EXPECT_FALSE(
        ::tinyrpc::http2::internal::parse_priority_fields(BufferView(short_block)).has_value());
}

TEST(Http2FrameTest, AHeadersFragmentReportsThePriorityBlockItRemoved) {
    // Pad length byte, five priority bytes, the block, then the padding.
    std::string frame;
    ::tinyrpc::http2::internal::append_frame(
        frame, ::tinyrpc::http2::internal::FrameType::Headers,
        ::tinyrpc::http2::internal::FLAG_PADDED | ::tinyrpc::http2::internal::FLAG_PRIORITY, 1,
        std::string("\x01"
                    "\x00\x00\x00\x05\x10"
                    "abc"
                    "\0",
                    10));
    const auto header = ::tinyrpc::http2::internal::parse_frame_header(BufferView(frame));
    ASSERT_TRUE(header.has_value());
    const auto fragment =
        ::tinyrpc::http2::internal::header_fragment(header.value(), BufferView(payload_of(frame)));
    ASSERT_TRUE(fragment.has_value());
    EXPECT_TRUE(fragment.value().has_priority);
    EXPECT_FALSE(fragment.value().priority.exclusive);
    EXPECT_EQ(fragment.value().priority.stream_dependency, 5U);
    EXPECT_EQ(fragment.value().priority.weight, 0x10U);
    EXPECT_EQ(fragment.value().bytes.as_string_view(), "abc");
}

}  // namespace