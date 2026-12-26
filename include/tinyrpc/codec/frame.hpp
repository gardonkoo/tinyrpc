#ifndef TINYRPC_CODEC_FRAME_HPP
#define TINYRPC_CODEC_FRAME_HPP

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>

#include "tinyrpc/codec/internal/crc32.hpp"
#include "tinyrpc/codec/internal/endian.hpp"
#include "tinyrpc/codec/internal/varint.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::codec {

// Message type discriminator carried in the frame header.
//
// UNARY_REQUEST / UNARY_RESPONSE carry the unary calls. STREAM_START, STREAM_MESSAGE,
// STREAM_END and STREAM_CANCEL drive the streaming operations, and STREAM_WINDOW_UPDATE
// carries their credit: a peer that never advertised RPC_FEATURE_STREAM_WINDOW never sees
// one, and a unary only peer sees none of the streaming types. PING is the opening frame
// that settles the version and the feature bits.
enum class MessageType : std::uint8_t {
    UNARY_REQUEST = 1,
    UNARY_RESPONSE = 2,
    STREAM_START = 3,
    STREAM_MESSAGE = 4,
    STREAM_END = 5,
    STREAM_CANCEL = 6,
    PING = 7,
    // Credit for one open stream, sent by the side that consumes. Only a peer that
    // advertised RPC_FEATURE_STREAM_WINDOW can read it, so a frame of this type never
    // crosses to an older one.
    STREAM_WINDOW_UPDATE = 8,
};

enum class FrameFlags : std::uint8_t {
    NONE = 0,
    END_STREAM = 0x01,
    // The frame body starts with a metadata block: a varint size followed by TLV
    // entries. Part of the one protocol version, so every peer this build talks to
    // understands it; a peer that does not rejects the flag as reserved, which is
    // the intended failure mode (loud, not silent).
    HAS_METADATA = 0x02,
    // The payload is a compressed block; the metadata block, the service name and the
    // method name stay plain, because routing, deadlines and credentials are read
    // before anybody would want to pay for a decompression. The algorithm is the one
    // the connection negotiated, and a peer that never advertised it rejects the frame
    // rather than guessing: a wrong guess turns a bug into a corrupted request.
    COMPRESSED = 0x04,
};

// Every bit above the three in use. A frame that sets one of them is refused, so a
// future flag reaches an older peer as an error instead of as a silently ignored field.
inline constexpr std::uint8_t RPC_FRAME_RESERVED_FLAGS_MASK = 0xF8;

// Tags of the metadata block. One entry is tag u8, length u8, value[length], with
// multi byte values little endian. A reader skips tags it does not know, so a
// later version can add one without a flag day; a known tag with an unexpected
// length, or the same tag twice, is rejected because the value would be
// ambiguous.
enum class MetadataTag : std::uint8_t {
    DEADLINE_UNIX_MS = 1,
    TRACE_ID = 2,
    SPAN_ID = 3,
    // Credential of the caller, verified by the server's auth link. Opaque to the
    // codec: a bearer token of any shape fits as long as it is at most
    // RPC_METADATA_MAX_TOKEN_SIZE bytes. Never reaches a handler, because a secret
    // that a service can log is a secret that ends up in a log.
    AUTH_TOKEN = 4,
    // Dedup key of a mutating call. Fixed width so a retry that re-sends it is
    // byte identical, which is what a dedup table keys on.
    IDEMPOTENCY_KEY = 5,
    // Who the server decided the caller is, written by the auth link. Bounded by
    // RPC_METADATA_MAX_IDENTITY_SIZE so an identity fits an audit line.
    CALLER_IDENTITY = 6,
    // How long the server suggests the caller keep before repeating this call. Only
    // travels downwards: a reply sets it, and nothing reads it from a request, because
    // the wait is a fact about the server's capacity that the caller cannot know.
    RETRY_HINT_MS = 7,
};

// A trace id is a 16 byte binary id, the same width as a W3C traceparent trace
// id. It travels raw rather than hex encoded so the block stays small.
using TraceId = std::array<std::uint8_t, RPC_TRACE_ID_SIZE>;

// Per request context that travels outside the payload, so a server can act on
// it without knowing the schema of the service. Every field is optional: a peer
// that negotiated version 1 sends none of them.
struct FrameMetadata {
    // Absolute wall clock deadline in milliseconds since the unix epoch, not a
    // relative timeout: the value survives queueing and lets the receiver tell a
    // request that is already stale from one that still has time left.
    std::optional<std::uint64_t> deadline_unix_ms;
    std::optional<TraceId> trace_id;
    std::optional<std::uint64_t> span_id;
    // Opaque credential, at most RPC_METADATA_MAX_TOKEN_SIZE bytes. Only travels
    // upwards: a client link attaches it, a server link consumes it.
    std::optional<std::string> auth_token;
    // Exactly RPC_METADATA_IDEMPOTENCY_KEY_SIZE bytes. A value of the wrong width
    // is rejected rather than truncated, because a truncated key dedups the wrong
    // calls together.
    std::optional<std::string> idempotency_key;
    // Set by the server's auth link, never by a peer: an inbound tag of this name
    // is dropped rather than trusted.
    std::optional<std::string> caller_identity;
    // A wait in milliseconds the server suggests before the caller repeats this call. Set on
    // a reply and never on a request: it is the one thing a caller cannot derive, because
    // only the server knows when the capacity it just ran out of comes back. Zero is not
    // "come back at once" but "no opinion", which is why the field is an optional.
    std::optional<std::uint32_t> retry_hint_ms;

    bool empty() const noexcept {
        return !deadline_unix_ms.has_value() && !trace_id.has_value() && !span_id.has_value() &&
               !auth_token.has_value() && !idempotency_key.has_value() &&
               !caller_identity.has_value() && !retry_hint_ms.has_value();
    }
};

// tag + length, one byte each: the values here are fixed size, and the whole
// block is capped by RPC_METADATA_MAX_SIZE unless the receiver says otherwise.
inline constexpr std::size_t RPC_METADATA_ENTRY_HEADER_SIZE = 2;
inline constexpr std::size_t RPC_METADATA_DEADLINE_SIZE = 8;
inline constexpr std::size_t RPC_METADATA_SPAN_SIZE = 8;
inline constexpr std::size_t RPC_METADATA_MAX_TOKEN_SIZE = 255;
inline constexpr std::size_t RPC_METADATA_MAX_IDENTITY_SIZE = 64;
inline constexpr std::size_t RPC_METADATA_IDEMPOTENCY_KEY_SIZE = 16;
inline constexpr std::size_t RPC_METADATA_RETRY_HINT_SIZE = 4;

inline constexpr std::size_t metadata_encoded_size(const FrameMetadata& metadata) noexcept {
    std::size_t size = 0;
    if (metadata.deadline_unix_ms.has_value()) {
        size += RPC_METADATA_ENTRY_HEADER_SIZE + RPC_METADATA_DEADLINE_SIZE;
    }
    if (metadata.trace_id.has_value()) {
        size += RPC_METADATA_ENTRY_HEADER_SIZE + RPC_TRACE_ID_SIZE;
    }
    if (metadata.span_id.has_value()) {
        size += RPC_METADATA_ENTRY_HEADER_SIZE + RPC_METADATA_SPAN_SIZE;
    }
    if (metadata.auth_token.has_value()) {
        size += RPC_METADATA_ENTRY_HEADER_SIZE + metadata.auth_token->size();
    }
    if (metadata.idempotency_key.has_value()) {
        size += RPC_METADATA_ENTRY_HEADER_SIZE + metadata.idempotency_key->size();
    }
    if (metadata.caller_identity.has_value()) {
        size += RPC_METADATA_ENTRY_HEADER_SIZE + metadata.caller_identity->size();
    }
    if (metadata.retry_hint_ms.has_value()) {
        size += RPC_METADATA_ENTRY_HEADER_SIZE + RPC_METADATA_RETRY_HINT_SIZE;
    }
    return size;
}

// Whether every variable width field fits its own limit. The block bound is a
// separate check, because a caller can be inside 1 KiB and still carry a 300 byte
// token that no entry header can describe.
inline Expected<void> validate_metadata(const FrameMetadata& metadata) noexcept {
    if (metadata.auth_token.has_value() &&
        (metadata.auth_token->empty() ||
         metadata.auth_token->size() > RPC_METADATA_MAX_TOKEN_SIZE)) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    if (metadata.idempotency_key.has_value() &&
        metadata.idempotency_key->size() != RPC_METADATA_IDEMPOTENCY_KEY_SIZE) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    if (metadata.caller_identity.has_value() &&
        (metadata.caller_identity->empty() ||
         metadata.caller_identity->size() > RPC_METADATA_MAX_IDENTITY_SIZE)) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    return make_ok();
}

// Writes the entries without the varint length prefix that precedes the block;
// the caller sizes the destination with metadata_encoded_size(). Fields are
// emitted in tag order so the same metadata always produces the same bytes.
inline void encode_metadata(const FrameMetadata& metadata, std::uint8_t* output) noexcept {
    std::uint8_t* cursor = output;
    if (metadata.deadline_unix_ms.has_value()) {
        *cursor++ = static_cast<std::uint8_t>(MetadataTag::DEADLINE_UNIX_MS);
        *cursor++ = static_cast<std::uint8_t>(RPC_METADATA_DEADLINE_SIZE);
        ::tinyrpc::codec::internal::store_u64_le(cursor, *metadata.deadline_unix_ms);
        cursor += RPC_METADATA_DEADLINE_SIZE;
    }
    if (metadata.trace_id.has_value()) {
        *cursor++ = static_cast<std::uint8_t>(MetadataTag::TRACE_ID);
        *cursor++ = static_cast<std::uint8_t>(RPC_TRACE_ID_SIZE);
        std::memcpy(cursor, metadata.trace_id->data(), RPC_TRACE_ID_SIZE);
        cursor += RPC_TRACE_ID_SIZE;
    }
    if (metadata.span_id.has_value()) {
        *cursor++ = static_cast<std::uint8_t>(MetadataTag::SPAN_ID);
        *cursor++ = static_cast<std::uint8_t>(RPC_METADATA_SPAN_SIZE);
        ::tinyrpc::codec::internal::store_u64_le(cursor, *metadata.span_id);
        cursor += RPC_METADATA_SPAN_SIZE;
    }
    if (metadata.auth_token.has_value()) {
        *cursor++ = static_cast<std::uint8_t>(MetadataTag::AUTH_TOKEN);
        *cursor++ = static_cast<std::uint8_t>(metadata.auth_token->size());
        std::copy_n(metadata.auth_token->begin(), metadata.auth_token->size(), cursor);
        cursor += metadata.auth_token->size();
    }
    if (metadata.idempotency_key.has_value()) {
        *cursor++ = static_cast<std::uint8_t>(MetadataTag::IDEMPOTENCY_KEY);
        *cursor++ = static_cast<std::uint8_t>(metadata.idempotency_key->size());
        std::copy_n(metadata.idempotency_key->begin(), metadata.idempotency_key->size(), cursor);
        cursor += metadata.idempotency_key->size();
    }
    if (metadata.caller_identity.has_value()) {
        *cursor++ = static_cast<std::uint8_t>(MetadataTag::CALLER_IDENTITY);
        *cursor++ = static_cast<std::uint8_t>(metadata.caller_identity->size());
        std::copy_n(metadata.caller_identity->begin(), metadata.caller_identity->size(), cursor);
        cursor += metadata.caller_identity->size();
    }
    if (metadata.retry_hint_ms.has_value()) {
        *cursor++ = static_cast<std::uint8_t>(MetadataTag::RETRY_HINT_MS);
        *cursor++ = static_cast<std::uint8_t>(RPC_METADATA_RETRY_HINT_SIZE);
        ::tinyrpc::codec::internal::store_u32_le(cursor, *metadata.retry_hint_ms);
        cursor += RPC_METADATA_RETRY_HINT_SIZE;
    }
}

// Parses one metadata block. An empty block is valid and yields empty metadata:
// that is what a peer sending only tags this build does not know looks like, and
// dropping such a frame would break forward compatibility.
//
// The bound is a parameter because it belongs to the receiver, not to the codec: the
// default is the library bound, and a receiver that wants a tighter cap for a confined
// peer passes its own. Nothing here depends on a protocol version, because there is
// only one.
inline Expected<FrameMetadata> decode_metadata(
    BufferView block, std::size_t max_size = RPC_METADATA_MAX_SIZE) noexcept {
    if (block.size() > max_size) {
        return ErrorCode::LIMIT_EXCEEDED;
    }
    FrameMetadata metadata;
    BufferView rest = block;
    while (!rest.empty()) {
        if (rest.size() < RPC_METADATA_ENTRY_HEADER_SIZE) {
            return ErrorCode::MALFORMED_FRAME;
        }
        const std::uint8_t tag = rest.data()[0];
        const std::size_t length = rest.data()[1];
        rest = rest.drop(RPC_METADATA_ENTRY_HEADER_SIZE);
        if (rest.size() < length) {
            return ErrorCode::TRUNCATED;
        }
        const BufferView value = rest.first(length);
        rest = rest.drop(length);
        switch (static_cast<MetadataTag>(tag)) {
            case MetadataTag::DEADLINE_UNIX_MS:
                if (length != RPC_METADATA_DEADLINE_SIZE || metadata.deadline_unix_ms.has_value()) {
                    return ErrorCode::MALFORMED_FRAME;
                }
                metadata.deadline_unix_ms = ::tinyrpc::codec::internal::load_u64_le(value.data());
                break;
            case MetadataTag::TRACE_ID: {
                if (length != RPC_TRACE_ID_SIZE || metadata.trace_id.has_value()) {
                    return ErrorCode::MALFORMED_FRAME;
                }
                TraceId trace_id{};
                std::memcpy(trace_id.data(), value.data(), RPC_TRACE_ID_SIZE);
                metadata.trace_id = trace_id;
                break;
            }
            case MetadataTag::SPAN_ID:
                if (length != RPC_METADATA_SPAN_SIZE || metadata.span_id.has_value()) {
                    return ErrorCode::MALFORMED_FRAME;
                }
                metadata.span_id = ::tinyrpc::codec::internal::load_u64_le(value.data());
                break;
            case MetadataTag::AUTH_TOKEN:
                // An empty credential is not a credential, and a repeat would leave two
                // answers to "who is calling"; both are malformed rather than last-wins.
                if (length == 0 || metadata.auth_token.has_value()) {
                    return ErrorCode::MALFORMED_FRAME;
                }
                metadata.auth_token =
                    std::string(reinterpret_cast<const char*>(value.data()), length);
                break;
            case MetadataTag::IDEMPOTENCY_KEY:
                if (length != RPC_METADATA_IDEMPOTENCY_KEY_SIZE ||
                    metadata.idempotency_key.has_value()) {
                    return ErrorCode::MALFORMED_FRAME;
                }
                metadata.idempotency_key =
                    std::string(reinterpret_cast<const char*>(value.data()), length);
                break;
            case MetadataTag::CALLER_IDENTITY:
                if (length == 0 || length > RPC_METADATA_MAX_IDENTITY_SIZE ||
                    metadata.caller_identity.has_value()) {
                    return ErrorCode::MALFORMED_FRAME;
                }
                metadata.caller_identity =
                    std::string(reinterpret_cast<const char*>(value.data()), length);
                break;
            case MetadataTag::RETRY_HINT_MS:
                if (length != RPC_METADATA_RETRY_HINT_SIZE || metadata.retry_hint_ms.has_value()) {
                    return ErrorCode::MALFORMED_FRAME;
                }
                metadata.retry_hint_ms = ::tinyrpc::codec::internal::load_u32_le(value.data());
                break;
            default:
                // Unknown tag: skip the value, that is what the TLV is for.
                break;
        }
    }
    return metadata;
}

// Application level status carried by response frames.
enum class RpcStatus : std::uint8_t {
    OK = 0,
    INVALID_REQUEST = 1,
    SERVICE_NOT_FOUND = 2,
    METHOD_NOT_FOUND = 3,
    DEADLINE_EXCEEDED = 4,
    OVERLOADED = 5,
    INTERNAL_ERROR = 6,
    NOT_SUPPORTED = 7,
    CANCELLED = 8,
    UNAUTHENTICATED = 9,
    // A peer that predates this value answers it as INTERNAL_ERROR after decoding, which
    // is the right shape: it cannot name the refusal, but it does not mistake it for a
    // success either.
    PERMISSION_DENIED = 10,
    // A budget ran out, as opposed to the process being busy. The two are worth telling apart
    // because a caller does different things with them: a spent budget says try the same peer
    // later with less, while OVERLOADED says this peer is the wrong one to be talking to right
    // now. Everything that refuses on a count -- a peer's connections, a connection's requests,
    // a method's capacity, a connection's in-flight bytes, a worker queue -- answers this.
    RESOURCE_EXHAUSTED = 11,
};

// Maps a local error to the status a peer is told. Lives here rather than in the
// server because the client needs the same answer for the other direction: an
// exported client span has to name the outcome of the call it recorded, and two
// copies of this table would drift apart the first time one side learns a new code.
inline constexpr RpcStatus to_rpc_status(ErrorCode error) noexcept {
    switch (error) {
        case ErrorCode::OK:
            return RpcStatus::OK;
        case ErrorCode::SERVICE_NOT_FOUND:
            return RpcStatus::SERVICE_NOT_FOUND;
        case ErrorCode::METHOD_NOT_FOUND:
            return RpcStatus::METHOD_NOT_FOUND;
        case ErrorCode::DEADLINE_EXCEEDED:
        case ErrorCode::CONNECTION_TIMEOUT:
            return RpcStatus::DEADLINE_EXCEEDED;
        case ErrorCode::OVERLOADED:
            return RpcStatus::OVERLOADED;
        case ErrorCode::RESOURCE_EXHAUSTED:
            return RpcStatus::RESOURCE_EXHAUSTED;
        case ErrorCode::RPC_CANCELLED:
            return RpcStatus::CANCELLED;
        case ErrorCode::UNAUTHENTICATED:
            return RpcStatus::UNAUTHENTICATED;
        case ErrorCode::PERMISSION_DENIED:
            return RpcStatus::PERMISSION_DENIED;
        case ErrorCode::INVALID_ARGUMENT:
        case ErrorCode::MALFORMED_FRAME:
        case ErrorCode::LIMIT_EXCEEDED:
            return RpcStatus::INVALID_REQUEST;
        case ErrorCode::NOT_SUPPORTED:
        case ErrorCode::UNSUPPORTED_FRAME_TYPE:
        case ErrorCode::UNSUPPORTED_VERSION:
            return RpcStatus::NOT_SUPPORTED;
        default:
            return RpcStatus::INTERNAL_ERROR;
    }
}

struct FrameHeader {
    MessageType type = MessageType::UNARY_REQUEST;
    std::uint8_t flags = 0;
    RpcStatus status = RpcStatus::OK;
    std::uint64_t request_id = 0;
    std::uint32_t frame_size = 0;
    // The CRC-32 at offset 20, over the header and the body together. Decoded with the rest
    // of the header, so a verifier does not read those four bytes twice.
    std::uint32_t checksum = 0;
};

// A decoded frame; all views point into the buffer passed to decode_frame().
struct Frame {
    FrameHeader header;
    BufferView encoded;
    BufferView service_name;
    BufferView method_name;
    BufferView payload;
    // Parsed metadata block; empty when the frame carries none, which is the
    // version 1 shape and the common case.
    FrameMetadata metadata;
};

inline constexpr bool has_metadata_flag(const FrameHeader& header) noexcept {
    return (header.flags & static_cast<std::uint8_t>(FrameFlags::HAS_METADATA)) != 0U;
}

// Trace context for a call made while serving `parent`: the trace id travels
// unchanged, the span id names the new hop. A caller that has no trace id of its
// own passes an empty metadata and gets an empty result, so propagation stays
// opt in at every level.
inline FrameMetadata child_metadata(const FrameMetadata& parent, std::uint64_t span_id) noexcept {
    FrameMetadata child;
    child.trace_id = parent.trace_id;
    child.span_id = span_id;
    return child;
}

// " trace=<32 hex> span=<16 hex>" for a request scoped log line, or an empty
// string when the peer sent neither. Callers place it at the end of a format
// string as %s; the logger only formats when its level is enabled, so a disabled
// level pays nothing for this.
inline std::string trace_log_fields(const FrameMetadata& metadata) {
    if (!metadata.trace_id.has_value() && !metadata.span_id.has_value()) {
        return {};
    }
    std::string fields;
    fields.reserve(64);
    if (metadata.trace_id.has_value()) {
        fields += " trace=";
        for (const std::uint8_t byte : *metadata.trace_id) {
            char pair[3];
            std::snprintf(pair, sizeof(pair), "%02x", byte);
            fields += pair;
        }
    }
    if (metadata.span_id.has_value()) {
        char span[24];
        std::snprintf(span, sizeof(span), " span=%016llx",
                      static_cast<unsigned long long>(*metadata.span_id));
        fields += span;
    }
    return fields;
}

inline constexpr bool is_stream_message_type(MessageType type) noexcept {
    return type == MessageType::STREAM_START || type == MessageType::STREAM_MESSAGE ||
           type == MessageType::STREAM_END || type == MessageType::STREAM_CANCEL;
}

inline constexpr bool is_known_message_type(std::uint8_t raw) noexcept {
    // STREAM_WINDOW_UPDATE sits after PING, so the range is spelled out rather than left
    // as a pair of bounds that would silently admit it or refuse it by accident.
    return (raw >= static_cast<std::uint8_t>(MessageType::UNARY_REQUEST) &&
            raw <= static_cast<std::uint8_t>(MessageType::PING)) ||
           raw == static_cast<std::uint8_t>(MessageType::STREAM_WINDOW_UPDATE);
}

inline constexpr bool is_known_rpc_status(std::uint8_t raw) noexcept {
    return raw <= static_cast<std::uint8_t>(RpcStatus::RESOURCE_EXHAUSTED);
}

// Protocol version range exchanged in a PING frame. Both directions use the same
// shape, {min u16, max u16} little endian: the client offers what it speaks, the
// server answers with its own range, and each side derives the version it will
// use as the top of the overlap.
struct ProtocolVersionRange {
    std::uint16_t min = 0;
    std::uint16_t max = 0;
};

inline constexpr bool ranges_overlap(const ProtocolVersionRange& a,
                                     const ProtocolVersionRange& b) noexcept {
    return a.min <= b.max && b.min <= a.max;
}

// Top of the overlap: the newest version both sides speak. Only meaningful when
// ranges_overlap() holds.
inline constexpr std::uint16_t negotiated_version(const ProtocolVersionRange& a,
                                                  const ProtocolVersionRange& b) noexcept {
    return a.max < b.max ? a.max : b.max;
}

inline void encode_version_range(const ProtocolVersionRange& range, std::uint8_t* output) noexcept {
    ::tinyrpc::codec::internal::store_u16_le(output, range.min);
    ::tinyrpc::codec::internal::store_u16_le(output + 2, range.max);
}

// Requires exactly one PING payload and a well formed range, so a peer cannot
// send a short range and have the tail read as zero.
inline Expected<ProtocolVersionRange> decode_version_range(BufferView payload) noexcept {
    if (payload.size() != RPC_PING_LEGACY_PAYLOAD_SIZE) {
        return ErrorCode::MALFORMED_FRAME;
    }
    ProtocolVersionRange range;
    range.min = ::tinyrpc::codec::internal::load_u16_le(payload.data());
    range.max = ::tinyrpc::codec::internal::load_u16_le(payload.data() + 2);
    if (range.min == 0 || range.max < range.min) {
        return ErrorCode::MALFORMED_FRAME;
    }
    return range;
}

// Credit for one stream, encoded where both sides read it: four bytes, little endian,
// like every other number on this wire.
inline void encode_window_update(std::uint32_t credit, std::uint8_t* output) noexcept {
    ::tinyrpc::codec::internal::store_u32_le(output, credit);
}

inline std::uint32_t decode_window_update(BufferView payload) noexcept {
    return ::tinyrpc::codec::internal::load_u32_le(payload.data());
}

// What a PING carries: the version range above, plus the optional features the sender
// can handle. The range is a promise about the frames both sides must understand; the
// bits are about the ones they may choose to use, so a peer that speaks the same version
// but has no compressor still negotiates cleanly.
struct Negotiation {
    ProtocolVersionRange range;
    std::uint32_t features = 0;
};

inline constexpr std::size_t RPC_NEGOTIATION_FEATURE_OFFSET = 4;

inline void encode_negotiation(const Negotiation& negotiation, std::uint8_t* output) noexcept {
    encode_version_range(negotiation.range, output);
    ::tinyrpc::codec::internal::store_u32_le(output + RPC_NEGOTIATION_FEATURE_OFFSET,
                                             negotiation.features);
}

// Accepts both shapes the payload has had: the four byte range and the eight byte one
// with features. The short form reads as "no features", which is exactly what a peer
// that predates them can do.
inline Expected<Negotiation> decode_negotiation(BufferView payload) noexcept {
    Negotiation negotiation;
    if (payload.size() == RPC_PING_LEGACY_PAYLOAD_SIZE) {
        const Expected<ProtocolVersionRange> range = decode_version_range(payload);
        if (!range) {
            return range.error();
        }
        negotiation.range = range.value();
        return negotiation;
    }
    if (payload.size() != RPC_PING_PAYLOAD_SIZE) {
        return ErrorCode::MALFORMED_FRAME;
    }
    const Expected<ProtocolVersionRange> range =
        decode_version_range(payload.first(RPC_PING_LEGACY_PAYLOAD_SIZE));
    if (!range) {
        return range.error();
    }
    negotiation.range = range.value();
    negotiation.features =
        ::tinyrpc::codec::internal::load_u32_le(payload.data() + RPC_NEGOTIATION_FEATURE_OFFSET);
    return negotiation;
}

// Total size of a frame that carries a metadata block of `metadata_size` bytes.
// A zero size means no block and no length prefix, so a frame without metadata
// keeps the version 1 shape byte for byte.
inline constexpr std::size_t frame_total_size(std::size_t metadata_size,
                                              std::size_t service_name_size,
                                              std::size_t method_name_size,
                                              std::size_t payload_size) noexcept {
    const std::size_t metadata_total =
        metadata_size == 0
            ? 0
            : ::tinyrpc::codec::internal::varint_encoded_size(metadata_size) + metadata_size;
    return RPC_FRAME_HEADER_SIZE + metadata_total +
           ::tinyrpc::codec::internal::varint_encoded_size(service_name_size) + service_name_size +
           ::tinyrpc::codec::internal::varint_encoded_size(method_name_size) + method_name_size +
           payload_size;
}

inline constexpr std::size_t frame_total_size(std::size_t service_name_size,
                                              std::size_t method_name_size,
                                              std::size_t payload_size) noexcept {
    return frame_total_size(0, service_name_size, method_name_size, payload_size);
}

// Serializes the fixed part of a header into output; the caller must provide
// RPC_FRAME_HEADER_PREFIX_SIZE writable bytes. The checksum is not written here: it covers
// nothing until the body exists.
inline void encode_frame_header(const FrameHeader& header, std::uint8_t* output) noexcept {
    ::tinyrpc::codec::internal::store_u16_le(output, RPC_FRAME_MAGIC);
    output[2] = RPC_FRAME_VERSION;
    output[3] = static_cast<std::uint8_t>(header.type);
    output[4] = header.flags;
    output[5] = static_cast<std::uint8_t>(header.status);
    ::tinyrpc::codec::internal::store_u16_le(output + 6, 0);
    ::tinyrpc::codec::internal::store_u64_le(output + 8, header.request_id);
    ::tinyrpc::codec::internal::store_u32_le(output + 16, header.frame_size);
}

// CRC-32 of a complete frame: the fixed part of the header, the four checksum bytes read as
// zero, then the rest of the frame in order, so one pass over the bytes is enough.
inline std::uint32_t frame_crc32(const std::uint8_t* data, std::size_t frame_size) noexcept {
    const std::uint8_t zeros[RPC_FRAME_CHECKSUM_SIZE] = {};
    std::uint32_t crc =
        ::tinyrpc::codec::internal::crc32_update(0U, data, RPC_FRAME_HEADER_PREFIX_SIZE);
    crc = ::tinyrpc::codec::internal::crc32_update(crc, zeros, RPC_FRAME_CHECKSUM_SIZE);
    return ::tinyrpc::codec::internal::crc32_update(crc, data + RPC_FRAME_HEADER_SIZE,
                                                    frame_size - RPC_FRAME_HEADER_SIZE);
}

// Recomputes the CRC-32 of a frame a caller assembled by hand, in place. The encoder below
// computes it as it writes; this exists for fixtures and adapters that write a header and a
// body themselves and still have to produce a frame a peer will accept.
inline Expected<void> seal_frame(MutableBufferView frame) noexcept {
    if (frame.size() < RPC_FRAME_HEADER_SIZE) {
        return ErrorCode::TRUNCATED;
    }
    std::uint8_t* data = frame.data();
    if (::tinyrpc::codec::internal::load_u16_le(data) != RPC_FRAME_MAGIC) {
        return ErrorCode::MALFORMED_FRAME;
    }
    const std::uint32_t frame_size = ::tinyrpc::codec::internal::load_u32_le(data + 16);
    if (frame_size < RPC_FRAME_HEADER_SIZE || frame_size > frame.size()) {
        return ErrorCode::MALFORMED_FRAME;
    }
    ::tinyrpc::codec::internal::store_u32_le(data + RPC_FRAME_HEADER_PREFIX_SIZE,
                                             frame_crc32(data, frame_size));
    return make_ok();
}

// Compares the CRC-32 a complete frame carries with the one its bytes produce.
inline Expected<void> verify_frame_checksum(const FrameHeader& header, BufferView input) noexcept {
    if (frame_crc32(input.data(), header.frame_size) != header.checksum) {
        return ErrorCode::FRAME_CHECKSUM_MISMATCH;
    }
    return make_ok();
}

// Parses and validates a frame header. The full frame does not need to be
// buffered yet; this is the resynchronization point for the read path.
inline Expected<FrameHeader> decode_frame_header(BufferView input) noexcept {
    if (input.size() < RPC_FRAME_HEADER_SIZE) {
        return ErrorCode::TRUNCATED;
    }
    const std::uint8_t* data = input.data();
    if (::tinyrpc::codec::internal::load_u16_le(data) != RPC_FRAME_MAGIC) {
        return ErrorCode::MALFORMED_FRAME;
    }
    if (data[2] != RPC_FRAME_VERSION) {
        return ErrorCode::UNSUPPORTED_VERSION;
    }
    if (!is_known_message_type(data[3])) {
        return ErrorCode::MALFORMED_FRAME;
    }
    if ((data[4] & RPC_FRAME_RESERVED_FLAGS_MASK) != 0U) {
        return ErrorCode::MALFORMED_FRAME;
    }
    if (!is_known_rpc_status(data[5])) {
        return ErrorCode::MALFORMED_FRAME;
    }
    if (::tinyrpc::codec::internal::load_u16_le(data + 6) != 0U) {
        return ErrorCode::MALFORMED_FRAME;
    }
    const std::uint32_t frame_size = ::tinyrpc::codec::internal::load_u32_le(data + 16);
    if (frame_size < RPC_FRAME_HEADER_SIZE) {
        return ErrorCode::MALFORMED_FRAME;
    }
    if (frame_size > RPC_FRAME_MAX_TOTAL_SIZE) {
        return ErrorCode::LIMIT_EXCEEDED;
    }
    if (input.size() < RPC_FRAME_HEADER_SIZE) {
        // The fixed part is in hand and the checksum is not. A read can split the header, so
        // this is a frame that has not arrived yet, not a broken one.
        return ErrorCode::TRUNCATED;
    }

    FrameHeader header;
    header.type = static_cast<MessageType>(data[3]);
    header.flags = data[4];
    header.status = static_cast<RpcStatus>(data[5]);
    header.request_id = ::tinyrpc::codec::internal::load_u64_le(data + 8);
    header.frame_size = frame_size;
    header.checksum = ::tinyrpc::codec::internal::load_u32_le(data + RPC_FRAME_HEADER_PREFIX_SIZE);
    return header;
}

// Decodes and validates one complete frame given an already parsed header. The
// read path parses the header once to learn the frame size and then decodes the
// body through this overload instead of re-parsing it.
//
// `metadata_bound` is the block bound the receiver enforces. It defaults to the library
// bound so an ordinary caller passes nothing; it is a parameter so a receiver that caps
// the block tighter than the library does not have to fork the decoder.
//
// The header is assumed to come from decode_frame_header(), so its message type,
// reserved flags, status and frame_size bound are already validated; the END_STREAM
// rejection and the per type shape rules of the body are what this layer decides.
inline Expected<Frame> decode_frame(const FrameHeader& header, BufferView input,
                                    std::size_t metadata_bound = RPC_METADATA_MAX_SIZE) noexcept {
    // A stream ends with a STREAM_END frame, not with this flag. One way to say "done" is
    // what keeps a half-closed peer unambiguous, so the bit stays refused rather than
    // becoming a second, weaker spelling of the same thing.
    if ((header.flags & static_cast<std::uint8_t>(FrameFlags::END_STREAM)) != 0U) {
        return ErrorCode::UNSUPPORTED_FRAME_TYPE;
    }
    if (header.frame_size > input.size()) {
        return ErrorCode::TRUNCATED;
    }
    // Before anything else is read out of these bytes: a corrupted request id, status,
    // frame_size or payload is refused here rather than turned into a request the peer never
    // sent. A frame that does not match its own checksum is not routed on.
    const Expected<void> verified = verify_frame_checksum(header, input);
    if (!verified) {
        return verified.error();
    }

    BufferView body =
        input.subview(RPC_FRAME_HEADER_SIZE, header.frame_size - RPC_FRAME_HEADER_SIZE);

    // The metadata block, when present, comes before the routing names: it is
    // self delimiting, so the cost of a frame without it is one flag test.
    FrameMetadata metadata;
    if (has_metadata_flag(header)) {
        BufferView block;
        const Expected<std::size_t> block_consumed =
            ::tinyrpc::codec::internal::decode_length_prefixed(body, metadata_bound, block);
        if (!block_consumed) {
            return block_consumed.error();
        }
        const Expected<FrameMetadata> parsed = decode_metadata(block, metadata_bound);
        if (!parsed) {
            return parsed.error();
        }
        metadata = parsed.value();
        body = body.drop(block_consumed.value());
    }

    BufferView service_name;
    const Expected<std::size_t> service_consumed =
        ::tinyrpc::codec::internal::decode_length_prefixed(body, RPC_MAX_SERVICE_NAME_LENGTH,
                                                           service_name);
    if (!service_consumed) {
        return service_consumed.error();
    }
    body = body.drop(service_consumed.value());

    BufferView method_name;
    const Expected<std::size_t> method_consumed =
        ::tinyrpc::codec::internal::decode_length_prefixed(body, RPC_MAX_METHOD_NAME_LENGTH,
                                                           method_name);
    if (!method_consumed) {
        return method_consumed.error();
    }
    body = body.drop(method_consumed.value());

    if (header.type == MessageType::UNARY_REQUEST &&
        (service_name.empty() || method_name.empty())) {
        return ErrorCode::MALFORMED_FRAME;
    }
    // A control frame carries no routing: its payload is the whole message, so a
    // peer that fills in a name is not speaking this protocol. It carries no
    // metadata either: a PING is answered before anything is dispatched, so there
    // would be nobody to read it.
    if (header.type == MessageType::PING &&
        (!service_name.empty() || !method_name.empty() || has_metadata_flag(header))) {
        return ErrorCode::MALFORMED_FRAME;
    }
    // The other control frame. A cancel names a request and carries nothing else: the
    // caller that sent it has already stopped waiting, so there is nobody left to read a
    // name, a body or a deadline.
    if (header.type == MessageType::STREAM_CANCEL &&
        (!service_name.empty() || !method_name.empty() || has_metadata_flag(header) ||
         !body.empty())) {
        return ErrorCode::MALFORMED_FRAME;
    }
    if (header.type == MessageType::STREAM_WINDOW_UPDATE &&
        (!service_name.empty() || !method_name.empty() || has_metadata_flag(header) ||
         body.size() != RPC_STREAM_WINDOW_UPDATE_PAYLOAD_SIZE)) {
        return ErrorCode::MALFORMED_FRAME;
    }
    if (body.size() > RPC_FRAME_MAX_PAYLOAD_SIZE) {
        return ErrorCode::LIMIT_EXCEEDED;
    }

    // Streaming frames. START opens a stream, so it carries the routing a unary request
    // carries. MESSAGE and END name the stream only by request id: the names already
    // travelled with START, and repeating them on every chunk would tax exactly the small
    // frames that make streaming worth doing.
    if (header.type == MessageType::STREAM_START && (service_name.empty() || method_name.empty())) {
        return ErrorCode::MALFORMED_FRAME;
    }
    if ((header.type == MessageType::STREAM_MESSAGE || header.type == MessageType::STREAM_END) &&
        (!service_name.empty() || !method_name.empty() || has_metadata_flag(header))) {
        return ErrorCode::MALFORMED_FRAME;
    }
    // END is a state change and nothing else. A payload on it would be a message the peer
    // meant to send before closing, so it is refused instead of being read as data.
    if (header.type == MessageType::STREAM_END && !body.empty()) {
        return ErrorCode::MALFORMED_FRAME;
    }

    Frame frame;
    frame.header = header;
    frame.encoded = input.first(header.frame_size);
    frame.service_name = service_name;
    frame.method_name = method_name;
    frame.payload = body;
    frame.metadata = metadata;
    return frame;
}

// Decodes and validates one complete frame.
//
// Streaming frames are decoded like any other: what a stream means across frames is the
// connection's business, not the decoder's.
inline Expected<Frame> decode_frame(BufferView input) noexcept {
    const Expected<FrameHeader> parsed_header = decode_frame_header(input);
    if (!parsed_header) {
        return parsed_header.error();
    }
    return decode_frame(parsed_header.value(), input);
}

// Encodes a complete frame into output.
//
// The frame size is validated before any byte is written, so a rejected encode
// leaves output untouched.
#if defined(__GNUC__) && !defined(__clang__)
// GCC 12/13 cannot see through std::vector::resize() inside the inlined growth
// path of Buffer::writable(), concludes the destination has size zero and
// reports a false -Warray-bounds / -Wstringop-overflow on the memcpy() calls
// below. This is the known family of false positives around copying bytes into
// a vector that just grew: GCC PR 107852 (array-bounds + stringop-overflow when
// copying into a vector), GCC PR 118817 ("'__builtin_memcpy' offset 80 is out
// of the bounds [0, 64]" after vector growth), and GCC PR 121487 (the same
// shape via resize_and_overwrite). The kernel reaches the same conclusion and
// disables -Warray-bounds for every GCC >= 10, noting it is "still broken in
// gcc-13" (init/Kconfig, GCC10_NO_ARRAY_BOUNDS, commit 3e00f5802fab). Nothing
// here is suppressed on clang, which compiles this file clean. The region is
// sized by writable() and asserted before the first byte.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Warray-bounds"
#pragma GCC diagnostic ignored "-Wstringop-overflow"
#endif
// Encodes a frame up to its body: the header, the routing and nothing else. The body is not
// written here but the checksum covers it, so a caller that already holds the bytes in a
// buffer of its own still hands them to the stream next to the prefix instead of copying
// them behind it first.
inline Expected<void> encode_frame_prefix(const FrameHeader& header, const FrameMetadata& metadata,
                                          BufferView service_name, BufferView method_name,
                                          BufferView payload, Buffer& output,
                                          std::size_t metadata_bound = RPC_METADATA_MAX_SIZE) {
    const std::size_t payload_size = payload.size();
    // Streaming frames are encodable, under the same shape rules the decoder enforces: a
    // START carries the routing, a MESSAGE carries only the id, and an END carries a status
    // and nothing else. Checked here as well so a sender cannot write a frame its own
    // decoder would refuse.
    if (header.type == MessageType::STREAM_START &&
        (service_name.size() == 0 || method_name.size() == 0)) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    if ((header.type == MessageType::STREAM_MESSAGE || header.type == MessageType::STREAM_END) &&
        (service_name.size() != 0 || method_name.size() != 0)) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    if (header.type == MessageType::STREAM_END && payload_size != 0) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    if ((header.flags & RPC_FRAME_RESERVED_FLAGS_MASK) != 0U) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    if (!is_known_rpc_status(static_cast<std::uint8_t>(header.status))) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    if (service_name.size() > RPC_MAX_SERVICE_NAME_LENGTH ||
        method_name.size() > RPC_MAX_METHOD_NAME_LENGTH) {
        return ErrorCode::LIMIT_EXCEEDED;
    }
    if (header.type == MessageType::UNARY_REQUEST &&
        (service_name.empty() || method_name.empty())) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    // A PING is answered before any dispatch, so a metadata block on one would
    // have no reader, and the negotiation stays a fixed shape frame.
    if (header.type == MessageType::PING &&
        (!service_name.empty() || !method_name.empty() ||
         (payload_size != RPC_PING_PAYLOAD_SIZE && payload_size != RPC_PING_LEGACY_PAYLOAD_SIZE) ||
         has_metadata_flag(header) || !metadata.empty())) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    // A cancel is a whole message: an id, and nothing else.
    if (header.type == MessageType::STREAM_CANCEL &&
        (!service_name.empty() || !method_name.empty() || payload_size != 0 ||
         has_metadata_flag(header) || !metadata.empty())) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    // A window update is a number: the id travels in the header, the credit is the whole
    // body, and a name or a block on it would have no reader.
    if (header.type == MessageType::STREAM_WINDOW_UPDATE &&
        (!service_name.empty() || !method_name.empty() || has_metadata_flag(header) ||
         !metadata.empty() || payload_size != RPC_STREAM_WINDOW_UPDATE_PAYLOAD_SIZE)) {
        return ErrorCode::INVALID_ARGUMENT;
    }

    const std::size_t metadata_size = metadata_encoded_size(metadata);
    // Two checks, because they fail for different reasons: a field wider than its
    // own limit cannot be described by a one byte length at all, while a block over
    // the bound is a peer that would reject the frame it is about to be sent.
    const Expected<void> valid = validate_metadata(metadata);
    if (!valid) {
        return valid.error();
    }
    if (metadata_size > metadata_bound) {
        return ErrorCode::LIMIT_EXCEEDED;
    }

    const std::size_t total =
        frame_total_size(metadata_size, service_name.size(), method_name.size(), payload_size);
    if (total > RPC_FRAME_MAX_TOTAL_SIZE) {
        return ErrorCode::LIMIT_EXCEEDED;
    }

    // The flag follows the payload of the block rather than the caller's word:
    // metadata with the flag clear would be dropped by the peer, and an empty
    // block behind a set flag would waste a varint on every frame.
    const std::uint8_t metadata_flag = static_cast<std::uint8_t>(FrameFlags::HAS_METADATA);
    FrameHeader encoded_header = header;
    encoded_header.flags = metadata_size == 0
                               ? static_cast<std::uint8_t>(header.flags & ~metadata_flag)
                               : static_cast<std::uint8_t>(header.flags | metadata_flag);
    encoded_header.frame_size = static_cast<std::uint32_t>(total);

    // Write the prefix through one writable region, then publish it once: a single
    // memcpy per field straight into the destination buffer, with no capacity check or
    // temporary Buffer per part. The body is not reserved here, because it is not
    // written here.
    const std::size_t prefix = total - payload_size;
    const MutableBufferView room = output.writable(prefix);
    assert(room.size() == prefix && "writable() must honour the requested size");
    std::uint8_t* cursor = room.data();
    encode_frame_header(encoded_header, cursor);
    // Cleared before the value is computed over it: writable() hands back whatever the
    // storage held, and a field cannot cover itself.
    ::tinyrpc::codec::internal::store_u32_le(cursor + RPC_FRAME_HEADER_PREFIX_SIZE, 0U);
    cursor += RPC_FRAME_HEADER_SIZE;

    if (metadata_size != 0) {
        const std::size_t metadata_prefix =
            ::tinyrpc::codec::internal::varint_encoded_size(metadata_size);
        cursor += ::tinyrpc::codec::internal::encode_varint(metadata_size, cursor, metadata_prefix);
        encode_metadata(metadata, cursor);
        cursor += metadata_size;
    }

    const std::size_t service_prefix =
        ::tinyrpc::codec::internal::varint_encoded_size(service_name.size());
    cursor +=
        ::tinyrpc::codec::internal::encode_varint(service_name.size(), cursor, service_prefix);
    if (!service_name.empty()) {
        std::memcpy(cursor, service_name.data(), service_name.size());
        cursor += service_name.size();
    }

    const std::size_t method_prefix =
        ::tinyrpc::codec::internal::varint_encoded_size(method_name.size());
    cursor += ::tinyrpc::codec::internal::encode_varint(method_name.size(), cursor, method_prefix);
    if (!method_name.empty()) {
        std::memcpy(cursor, method_name.data(), method_name.size());
        cursor += method_name.size();
    }

    {
        // The prefix is written except for the field itself, so the CRC is the fixed
        // header, the zeroed field, the routing, then the body where the caller holds it.
        // No copy of the body: the send path keeps handing it to the stream separately.
        const std::uint8_t zeros[RPC_FRAME_CHECKSUM_SIZE] = {};
        std::uint32_t crc =
            ::tinyrpc::codec::internal::crc32_update(0U, room.data(), RPC_FRAME_HEADER_PREFIX_SIZE);
        crc = ::tinyrpc::codec::internal::crc32_update(crc, zeros, RPC_FRAME_CHECKSUM_SIZE);
        crc = ::tinyrpc::codec::internal::crc32_update(crc, room.data() + RPC_FRAME_HEADER_SIZE,
                                                       prefix - RPC_FRAME_HEADER_SIZE);
        if (payload_size != 0) {
            crc = ::tinyrpc::codec::internal::crc32_update(crc, payload.data(), payload_size);
        }
        ::tinyrpc::codec::internal::store_u32_le(room.data() + RPC_FRAME_HEADER_PREFIX_SIZE, crc);
    }
    output.commit(prefix);
    return make_ok();
}

// Encodes a frame whole: the prefix first, then the body behind it. One buffer, one write,
// which is what every caller except the reply path wants.
inline Expected<void> encode_frame(const FrameHeader& header, const FrameMetadata& metadata,
                                   BufferView service_name, BufferView method_name,
                                   BufferView payload, Buffer& output,
                                   std::size_t metadata_bound = RPC_METADATA_MAX_SIZE) {
    const Expected<void> prefixed = encode_frame_prefix(header, metadata, service_name, method_name,
                                                        payload, output, metadata_bound);
    if (!prefixed.has_value()) {
        return prefixed.error();
    }
    output.append(payload);
    return make_ok();
}

// Prefix only, without a metadata block: a header that asks for one is rejected rather
// than silently cleared, so a caller that meant to send a deadline cannot lose it.
inline Expected<void> encode_frame_prefix(const FrameHeader& header, BufferView service_name,
                                          BufferView method_name, BufferView payload,
                                          Buffer& output) {
    if (has_metadata_flag(header)) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    return encode_frame_prefix(header, FrameMetadata{}, service_name, method_name, payload, output);
}

// Encodes a frame without a metadata block. Rejects the HAS_METADATA flag rather
// than silently clearing it, so a caller that meant to send a deadline cannot
// lose it: use the overload above.
inline Expected<void> encode_frame(const FrameHeader& header, BufferView service_name,
                                   BufferView method_name, BufferView payload, Buffer& output) {
    if (has_metadata_flag(header)) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    return encode_frame(header, FrameMetadata{}, service_name, method_name, payload, output);
}
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

}  // namespace tinyrpc::codec

#endif  // TINYRPC_CODEC_FRAME_HPP
