#ifndef TINYRPC_HTTP2_FRAME_HPP
#define TINYRPC_HTTP2_FRAME_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::http2 {

struct Setting {
    std::uint16_t id = 0;
    std::uint32_t value = 0;
};

namespace internal {

// The HTTP/2 framing layer, and nothing above it.
//
// Everything here is a pure function over bytes: a frame header in, a struct out, or a
// struct in and the bytes that frame it out. No socket, no allocation of its own, no
// connection state. That is what lets the frame rules be tested against the constants in
// RFC 9113 one at a time, and it is why the server above can assume that anything it
// receives has already been checked for shape.

// A client opens an HTTP/2 connection by sending this, followed by a SETTINGS frame. A
// server that does not see it is not talking to an HTTP/2 client, whatever it sent.
inline constexpr std::string_view CLIENT_PREFACE = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";

inline constexpr std::size_t FRAME_HEADER_SIZE = 9;
inline constexpr std::uint32_t DEFAULT_MAX_FRAME_SIZE = HTTP2_MAX_FRAME_SIZE;
// The wire format carries the length in 24 bits, so this is the hardest ceiling the
// protocol allows; a SETTINGS frame may advertise anything up to it.
inline constexpr std::uint32_t MAX_FRAME_SIZE_LIMIT = 16'777'215;
inline constexpr std::uint32_t DEFAULT_INITIAL_WINDOW_SIZE = 65'535;
inline constexpr std::uint32_t MAX_WINDOW_SIZE = 2'147'483'647;

enum class FrameType : std::uint8_t {
    Data = 0,
    Headers = 1,
    Priority = 2,
    RstStream = 3,
    Settings = 4,
    PushPromise = 5,
    Ping = 6,
    GoAway = 7,
    WindowUpdate = 8,
    Continuation = 9,
};

// A type byte we do not implement: the protocol says a peer must ignore a frame it does
// not know, so this is a value to recognise rather than a parse failure.
constexpr bool is_known_frame_type(FrameType type) noexcept {
    switch (type) {
        case FrameType::Data:
        case FrameType::Headers:
        case FrameType::Priority:
        case FrameType::RstStream:
        case FrameType::Settings:
        case FrameType::PushPromise:
        case FrameType::Ping:
        case FrameType::GoAway:
        case FrameType::WindowUpdate:
        case FrameType::Continuation:
            return true;
    }
    return false;
}

// Flag bits are per type, and the same bit means different things: 0x1 is END_STREAM on
// DATA and ACK on SETTINGS. The names below are the ones this server reads.
inline constexpr std::uint8_t FLAG_END_STREAM = 0x1;
inline constexpr std::uint8_t FLAG_ACK = 0x1;
inline constexpr std::uint8_t FLAG_END_HEADERS = 0x4;
inline constexpr std::uint8_t FLAG_PADDED = 0x8;
inline constexpr std::uint8_t FLAG_PRIORITY = 0x20;

// Connection and stream error codes, RFC 9113 section 7. A GOAWAY or RST_STREAM carries
// one, so the numbers a peer sees are the protocol's, not ours.
enum class FrameError : std::uint32_t {
    NoError = 0,
    Protocol = 1,
    Internal = 2,
    FlowControl = 3,
    SettingsTimeout = 4,
    StreamClosed = 5,
    FrameSize = 6,
    RefusedStream = 7,
    Cancel = 8,
    Compression = 9,
    Connect = 10,
    EnhanceYourCalm = 11,
    InadequateSecurity = 12,
    Http11Required = 13,
};

// SETTINGS identifiers, RFC 9113 section 6.5.2.
inline constexpr std::uint16_t SETTING_HEADER_TABLE_SIZE = 0x1;
inline constexpr std::uint16_t SETTING_ENABLE_PUSH = 0x2;
inline constexpr std::uint16_t SETTING_MAX_CONCURRENT_STREAMS = 0x3;
inline constexpr std::uint16_t SETTING_INITIAL_WINDOW_SIZE = 0x4;
inline constexpr std::uint16_t SETTING_MAX_FRAME_SIZE = 0x5;
inline constexpr std::uint16_t SETTING_MAX_HEADER_LIST_SIZE = 0x6;
// What we put in our SETTINGS frame: no server push (gRPC never uses it), the table size
// the decoder will honour, how many streams we accept, and the two budgets a peer needs
// to know before it sends a request.
inline constexpr std::array<std::pair<std::uint16_t, std::uint32_t>, 5> SERVER_SETTINGS{{
    {SETTING_ENABLE_PUSH, 0},
    {SETTING_HEADER_TABLE_SIZE, static_cast<std::uint32_t>(HTTP2_HEADER_TABLE_SIZE)},
    {SETTING_MAX_CONCURRENT_STREAMS, static_cast<std::uint32_t>(HTTP2_MAX_CONCURRENT_STREAMS)},
    {SETTING_MAX_FRAME_SIZE, HTTP2_MAX_FRAME_SIZE},
    {SETTING_MAX_HEADER_LIST_SIZE, static_cast<std::uint32_t>(HTTP2_MAX_HEADER_LIST_SIZE)},
}};

struct FrameHeader {
    std::uint32_t length = 0;
    FrameType type = FrameType::Data;
    std::uint8_t flags = 0;
    // The R bit of the wire format is reserved and ignored on receipt, so a frame whose
    // top bit was set parses to the same stream id as one that was not.
    std::uint32_t stream_id = 0;
};

constexpr bool has_flag(const FrameHeader& header, std::uint8_t flag) noexcept {
    return (header.flags & flag) != 0;
}

// RFC 9113 section 5.1.1: a client opens streams with odd identifiers, in increasing order,
// and never reuses one. A server that reads a stream it did not open, or a lower identifier
// than one it already accepted, is looking at a peer that has lost track of the connection --
// the frames after that point cannot be attributed to the right call, so the connection ends
// rather than one stream.
constexpr bool is_client_stream_id(std::uint32_t stream_id) noexcept {
    return stream_id != 0 && (stream_id % 2U) == 1U;
}

// Reads the nine byte header. TRUNCATED means "not yet": the caller keeps the bytes and
// waits. A length above MAX_FRAME_SIZE_LIMIT cannot come off the wire, so it is reported as
// a malformed frame rather than trusted.
inline Expected<FrameHeader> parse_frame_header(BufferView bytes) {
    if (bytes.size() < FRAME_HEADER_SIZE) {
        return ErrorCode::TRUNCATED;
    }
    const std::uint8_t* data = bytes.data();
    FrameHeader header;
    header.length = (static_cast<std::uint32_t>(data[0]) << 16U) |
                    (static_cast<std::uint32_t>(data[1]) << 8U) |
                    static_cast<std::uint32_t>(data[2]);
    header.type = static_cast<FrameType>(data[3]);
    header.flags = data[4];
    header.stream_id =
        ((static_cast<std::uint32_t>(data[5]) << 24U) |
         (static_cast<std::uint32_t>(data[6]) << 16U) |
         (static_cast<std::uint32_t>(data[7]) << 8U) | static_cast<std::uint32_t>(data[8])) &
        0x7FFFFFFFU;
    return header;
}

// Appends one frame: the nine byte header followed by the caller's payload. Used for the
// frames with nothing to do, where the payload is already the bytes on the wire.
inline void append_frame(std::string& out, FrameType type, std::uint8_t flags,
                         std::uint32_t stream_id, std::string_view payload) {
    const std::uint32_t length = static_cast<std::uint32_t>(payload.size());
    out.push_back(static_cast<char>((length >> 16U) & 0xFFU));
    out.push_back(static_cast<char>((length >> 8U) & 0xFFU));
    out.push_back(static_cast<char>(length & 0xFFU));
    out.push_back(static_cast<char>(type));
    out.push_back(static_cast<char>(flags));
    const std::uint32_t masked = stream_id & 0x7FFFFFFFU;
    out.push_back(static_cast<char>((masked >> 24U) & 0xFFU));
    out.push_back(static_cast<char>((masked >> 16U) & 0xFFU));
    out.push_back(static_cast<char>((masked >> 8U) & 0xFFU));
    out.push_back(static_cast<char>(masked & 0xFFU));
    out.append(payload);
}

inline void append_uint32(std::string& out, std::uint32_t value) {
    out.push_back(static_cast<char>((value >> 24U) & 0xFFU));
    out.push_back(static_cast<char>((value >> 16U) & 0xFFU));
    out.push_back(static_cast<char>((value >> 8U) & 0xFFU));
    out.push_back(static_cast<char>(value & 0xFFU));
}

// A SETTINGS payload is a whole number of six byte entries. A partial entry is a frame
// size error, which is the protocol's own verdict, not a lenient parse.
inline Expected<std::vector<Setting>> parse_settings(BufferView payload) {
    if (payload.size() % 6 != 0) {
        return ErrorCode::HTTP2_MALFORMED_FRAME;
    }
    const std::size_t count = payload.size() / 6;
    if (count > HTTP2_MAX_SETTINGS_COUNT) {
        return ErrorCode::LIMIT_EXCEEDED;
    }
    std::vector<Setting> settings;
    settings.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        const std::uint8_t* entry = payload.data() + index * 6;
        Setting setting;
        setting.id = static_cast<std::uint16_t>((static_cast<std::uint16_t>(entry[0]) << 8U) |
                                                static_cast<std::uint16_t>(entry[1]));
        setting.value = (static_cast<std::uint32_t>(entry[2]) << 24U) |
                        (static_cast<std::uint32_t>(entry[3]) << 16U) |
                        (static_cast<std::uint32_t>(entry[4]) << 8U) |
                        static_cast<std::uint32_t>(entry[5]);
        settings.push_back(setting);
    }
    return settings;
}

inline std::string make_settings_frame(const std::vector<Setting>& settings, std::uint8_t flags) {
    std::string payload;
    payload.reserve(settings.size() * 6);
    for (const Setting& setting : settings) {
        payload.push_back(static_cast<char>((setting.id >> 8U) & 0xFFU));
        payload.push_back(static_cast<char>(setting.id & 0xFFU));
        append_uint32(payload, setting.value);
    }
    std::string out;
    append_frame(out, FrameType::Settings, flags, 0, payload);
    return out;
}

// The SETTINGS a server opens with: what this endpoint accepts, before the peer has
// said anything. The per-stream receive window is the protocol's own 65535 unless it is
// configured otherwise, and then it is sent so the peer sizes our send window to match.
inline std::string make_server_settings_frame(
    std::uint32_t initial_window_size = DEFAULT_INITIAL_WINDOW_SIZE) {
    std::string payload;
    payload.reserve((SERVER_SETTINGS.size() + 1U) * 6U);
    for (const auto& [id, value] : SERVER_SETTINGS) {
        payload.push_back(static_cast<char>((id >> 8U) & 0xFFU));
        payload.push_back(static_cast<char>(id & 0xFFU));
        append_uint32(payload, value);
    }
    if (initial_window_size != DEFAULT_INITIAL_WINDOW_SIZE) {
        payload.push_back(static_cast<char>((SETTING_INITIAL_WINDOW_SIZE >> 8U) & 0xFFU));
        payload.push_back(static_cast<char>(SETTING_INITIAL_WINDOW_SIZE & 0xFFU));
        append_uint32(payload, initial_window_size);
    }
    std::string out;
    append_frame(out, FrameType::Settings, 0, 0, payload);
    return out;
}

inline std::string make_settings_ack() {
    std::string out;
    append_frame(out, FrameType::Settings, FLAG_ACK, 0, std::string_view());
    return out;
}

// WINDOW_UPDATE carries a 31 bit increment. Zero is a protocol error: it tells the peer
// nothing and, if accepted, would let a stalled stream look alive forever.
inline Expected<std::uint32_t> parse_window_update(BufferView payload) {
    if (payload.size() != 4) {
        return ErrorCode::HTTP2_MALFORMED_FRAME;
    }
    const std::uint8_t* data = payload.data();
    const std::uint32_t increment =
        ((static_cast<std::uint32_t>(data[0]) << 24U) |
         (static_cast<std::uint32_t>(data[1]) << 16U) |
         (static_cast<std::uint32_t>(data[2]) << 8U) | static_cast<std::uint32_t>(data[3])) &
        0x7FFFFFFFU;
    if (increment == 0) {
        return ErrorCode::HTTP2_PROTOCOL_ERROR;
    }
    return increment;
}

inline std::string make_window_update(std::uint32_t stream_id, std::uint32_t increment) {
    std::string payload;
    append_uint32(payload, increment & 0x7FFFFFFFU);
    std::string out;
    append_frame(out, FrameType::WindowUpdate, 0, stream_id, payload);
    return out;
}

inline std::string make_rst_stream(std::uint32_t stream_id, FrameError error) {
    std::string payload;
    append_uint32(payload, static_cast<std::uint32_t>(error));
    std::string out;
    append_frame(out, FrameType::RstStream, 0, stream_id, payload);
    return out;
}

// The error code a RST_STREAM carries. A payload of any other length is malformed; the
// stream is closed either way, so the caller only needs to know why.
inline Expected<FrameError> parse_rst_stream(BufferView payload) {
    if (payload.size() != 4) {
        return ErrorCode::HTTP2_MALFORMED_FRAME;
    }
    const std::uint8_t* data = payload.data();
    const std::uint32_t code = (static_cast<std::uint32_t>(data[0]) << 24U) |
                               (static_cast<std::uint32_t>(data[1]) << 16U) |
                               (static_cast<std::uint32_t>(data[2]) << 8U) |
                               static_cast<std::uint32_t>(data[3]);
    return static_cast<FrameError>(code);
}

inline std::string make_ping(bool ack, const std::array<std::uint8_t, 8>& payload) {
    std::string out;
    const std::string_view bytes(reinterpret_cast<const char*>(payload.data()), payload.size());
    append_frame(out, FrameType::Ping, ack ? FLAG_ACK : 0, 0, bytes);
    return out;
}

// A server that is shutting down sends GOAWAY: the last stream it will look at, why, and
// optionally a debugging string. The string is capped so the frame cannot be used to
// reflect unbounded text back at a peer's logs.
inline std::string make_goaway(std::uint32_t last_stream_id, FrameError error,
                               std::string_view debug) {
    std::string payload;
    append_uint32(payload, last_stream_id & 0x7FFFFFFFU);
    append_uint32(payload, static_cast<std::uint32_t>(error));
    payload.append(debug.substr(0, 256));
    std::string out;
    append_frame(out, FrameType::GoAway, 0, 0, payload);
    return out;
}

struct GoAway {
    std::uint32_t last_stream_id = 0;
    FrameError error = FrameError::NoError;
    std::string debug;
};

inline Expected<GoAway> parse_goaway(BufferView payload) {
    if (payload.size() < 8) {
        return ErrorCode::HTTP2_MALFORMED_FRAME;
    }
    const std::uint8_t* data = payload.data();
    GoAway result;
    result.last_stream_id =
        ((static_cast<std::uint32_t>(data[0]) << 24U) |
         (static_cast<std::uint32_t>(data[1]) << 16U) |
         (static_cast<std::uint32_t>(data[2]) << 8U) | static_cast<std::uint32_t>(data[3])) &
        0x7FFFFFFFU;
    result.error = static_cast<FrameError>((static_cast<std::uint32_t>(data[4]) << 24U) |
                                           (static_cast<std::uint32_t>(data[5]) << 16U) |
                                           (static_cast<std::uint32_t>(data[6]) << 8U) |
                                           static_cast<std::uint32_t>(data[7]));
    result.debug.assign(payload.drop(8).as_string_view());
    return result;
}

// The priority fields a HEADERS frame carries when its PRIORITY flag is set, and the
// whole payload of a PRIORITY frame: one exclusive bit, a 31-bit dependency and a weight.
struct PriorityFields {
    bool exclusive = false;
    std::uint32_t stream_dependency = 0;
    std::uint8_t weight = 0;
};

inline Expected<PriorityFields> parse_priority_fields(BufferView bytes) {
    if (bytes.size() < 5) {
        return ErrorCode::HTTP2_MALFORMED_FRAME;
    }
    const std::uint8_t* data = bytes.data();
    PriorityFields fields;
    fields.exclusive = (data[0] & 0x80U) != 0;
    fields.stream_dependency =
        ((static_cast<std::uint32_t>(data[0] & 0x7FU) << 24U) |
         (static_cast<std::uint32_t>(data[1]) << 16U) |
         (static_cast<std::uint32_t>(data[2]) << 8U) | static_cast<std::uint32_t>(data[3]));
    fields.weight = data[4];
    return fields;
}

// A HEADERS or CONTINUATION fragment with the optional prefixes removed. Only HEADERS
// defines the PADDED and PRIORITY flags (RFC 9113 sections 6.2 and 6.10); the same bits
// on a CONTINUATION frame are undefined flags, which section 4.1 says to ignore rather
// than read as a padding length that would eat the fragment. What remains is the HPACK
// fragment, which is what the decoder concatenates. The priority block, when the frame
// carried one, is reported so the caller can rule on it.
struct HeaderFragment {
    BufferView bytes;
    bool has_priority = false;
    PriorityFields priority{};
};

inline Expected<HeaderFragment> header_fragment(const FrameHeader& header, BufferView payload) {
    const bool headers_frame = header.type == FrameType::Headers;
    std::size_t offset = 0;
    std::size_t length = payload.size();
    if (headers_frame && has_flag(header, FLAG_PADDED)) {
        if (length < 1) {
            return ErrorCode::HTTP2_MALFORMED_FRAME;
        }
        const std::size_t padding = payload.data()[0];
        offset += 1;
        length -= 1;
        if (padding > length) {
            return ErrorCode::HTTP2_MALFORMED_FRAME;
        }
        length -= padding;
    }
    HeaderFragment fragment;
    if (headers_frame && has_flag(header, FLAG_PRIORITY)) {
        const auto fields = parse_priority_fields(payload.subview(offset, length));
        if (!fields.has_value()) {
            return fields.error();
        }
        fragment.has_priority = true;
        fragment.priority = fields.value();
        offset += 5;
        length -= 5;
    }
    fragment.bytes = payload.subview(offset, length);
    return fragment;
}

// The body of a DATA frame with its padding removed. DATA is the other frame type that
// defines PADDED: the pad length is the first payload byte and must leave room for the
// padding it announces. Flow control still counts the whole payload, padding included
// (RFC 9113 section 6.9.1), which is why the caller keeps the original size.
struct DataPayload {
    BufferView data;
};

inline Expected<DataPayload> data_payload(const FrameHeader& header, BufferView payload) {
    std::size_t offset = 0;
    std::size_t length = payload.size();
    if (has_flag(header, FLAG_PADDED)) {
        if (length < 1) {
            return ErrorCode::HTTP2_MALFORMED_FRAME;
        }
        const std::size_t padding = payload.data()[0];
        offset += 1;
        length -= 1;
        if (padding > length) {
            return ErrorCode::HTTP2_MALFORMED_FRAME;
        }
        length -= padding;
    }
    return DataPayload{payload.subview(offset, length)};
}

// Adds a signed window delta, refusing to grow a window past 2^31-1. A negative window is
// legal after SETTINGS_INITIAL_WINDOW_SIZE drops, so only the upper protocol bound is
// rejected here. Both ends of a connection use this for the windows they send into.
inline bool add_window(std::int64_t& window, std::int64_t delta) {
    const auto maximum = static_cast<std::int64_t>(MAX_WINDOW_SIZE);
    if (delta > 0 && window > maximum - delta) {
        return false;
    }
    window += delta;
    return true;
}

// What a peer told us it can take, and what we owe it. Only the three knobs this server
// acts on are kept; the rest are read and discarded, which is what the protocol asks.
struct PeerSettings {
    std::uint32_t header_table_size = 4096;
    std::uint32_t max_concurrent_streams = 0xFFFFFFFFU;
    std::uint32_t max_frame_size = DEFAULT_MAX_FRAME_SIZE;
    std::uint32_t initial_window_size = DEFAULT_INITIAL_WINDOW_SIZE;
};

// Folds one SETTINGS payload into `state`. A value the protocol forbids is an error the
// caller turns into a connection error: MAX_FRAME_SIZE outside its range, an initial
// window above 2^31-1, and ENABLE_PUSH set to anything but 0 from a client.
inline Expected<void> apply_settings(BufferView payload, PeerSettings& state) {
    const auto parsed = parse_settings(payload);
    if (!parsed.has_value()) {
        return parsed.error();
    }
    for (const Setting& setting : parsed.value()) {
        switch (setting.id) {
            case SETTING_HEADER_TABLE_SIZE:
                state.header_table_size = setting.value;
                break;
            case SETTING_ENABLE_PUSH:
                if (setting.value > 1) {
                    return ErrorCode::HTTP2_PROTOCOL_ERROR;
                }
                break;
            case SETTING_MAX_CONCURRENT_STREAMS:
                state.max_concurrent_streams = setting.value;
                break;
            case SETTING_INITIAL_WINDOW_SIZE:
                if (setting.value > MAX_WINDOW_SIZE) {
                    return ErrorCode::HTTP2_PROTOCOL_ERROR;
                }
                state.initial_window_size = setting.value;
                break;
            case SETTING_MAX_FRAME_SIZE:
                if (setting.value < DEFAULT_MAX_FRAME_SIZE ||
                    setting.value > MAX_FRAME_SIZE_LIMIT) {
                    return ErrorCode::HTTP2_PROTOCOL_ERROR;
                }
                state.max_frame_size = setting.value;
                break;
            default:
                // MAX_HEADER_LIST_SIZE and anything we do not implement: read, not acted on.
                break;
        }
    }
    return make_ok();
}

}  // namespace internal

}  // namespace tinyrpc::http2

#endif  // TINYRPC_HTTP2_FRAME_HPP