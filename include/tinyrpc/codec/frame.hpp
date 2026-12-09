#ifndef TINYRPC_CODEC_FRAME_HPP
#define TINYRPC_CODEC_FRAME_HPP

#include <cstddef>
#include <cstdint>

#include "tinyrpc/codec/endian.hpp"
#include "tinyrpc/codec/varint.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::codec {

// Message type discriminator carried in the frame header.
//
// v1 only produces and consumes UNARY_REQUEST / UNARY_RESPONSE. The streaming
// values are reserved so that v2 can add server streaming, client streaming and
// bidirectional streaming without changing the wire format.
enum class MessageType : std::uint8_t {
    UNARY_REQUEST = 1,
    UNARY_RESPONSE = 2,
    STREAM_START = 3,
    STREAM_MESSAGE = 4,
    STREAM_END = 5,
    STREAM_CANCEL = 6,
    PING = 7,
};

enum class FrameFlags : std::uint8_t {
    NONE = 0,
    END_STREAM = 0x01,
};

inline constexpr std::uint8_t RPC_FRAME_RESERVED_FLAGS_MASK = 0xFE;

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
};

struct FrameHeader {
    MessageType type = MessageType::UNARY_REQUEST;
    std::uint8_t flags = 0;
    RpcStatus status = RpcStatus::OK;
    std::uint64_t request_id = 0;
    std::uint32_t frame_size = 0;
};

// A decoded frame; all views point into the buffer passed to decode_frame().
struct Frame {
    FrameHeader header;
    BufferView encoded;
    BufferView service_name;
    BufferView method_name;
    BufferView payload;
};

inline constexpr bool is_stream_message_type(MessageType type) noexcept {
    return type == MessageType::STREAM_START || type == MessageType::STREAM_MESSAGE ||
           type == MessageType::STREAM_END || type == MessageType::STREAM_CANCEL;
}

inline constexpr bool is_known_message_type(std::uint8_t raw) noexcept {
    return raw >= static_cast<std::uint8_t>(MessageType::UNARY_REQUEST) &&
           raw <= static_cast<std::uint8_t>(MessageType::PING);
}

inline constexpr bool is_known_rpc_status(std::uint8_t raw) noexcept {
    return raw <= static_cast<std::uint8_t>(RpcStatus::CANCELLED);
}

inline constexpr std::size_t frame_total_size(std::size_t service_name_size,
                                              std::size_t method_name_size,
                                              std::size_t payload_size) noexcept {
    return RPC_FRAME_HEADER_SIZE + varint_encoded_size(service_name_size) + service_name_size +
           varint_encoded_size(method_name_size) + method_name_size + payload_size;
}

// Serializes header into output; the caller must provide
// RPC_FRAME_HEADER_SIZE writable bytes.
inline void encode_frame_header(const FrameHeader& header, std::uint8_t* output) noexcept {
    store_u16_le(output, RPC_FRAME_MAGIC);
    output[2] = RPC_FRAME_VERSION;
    output[3] = static_cast<std::uint8_t>(header.type);
    output[4] = header.flags;
    output[5] = static_cast<std::uint8_t>(header.status);
    store_u16_le(output + 6, 0);
    store_u64_le(output + 8, header.request_id);
    store_u32_le(output + 16, header.frame_size);
}

// Parses and validates a frame header. The full frame does not need to be
// buffered yet; this is the resynchronization point for the read path.
inline Expected<FrameHeader> decode_frame_header(BufferView input) noexcept {
    if (input.size() < RPC_FRAME_HEADER_SIZE) {
        return ErrorCode::TRUNCATED;
    }
    const std::uint8_t* data = input.data();
    if (load_u16_le(data) != RPC_FRAME_MAGIC) {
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
    if (load_u16_le(data + 6) != 0U) {
        return ErrorCode::MALFORMED_FRAME;
    }
    const std::uint32_t frame_size = load_u32_le(data + 16);
    if (frame_size < RPC_FRAME_HEADER_SIZE) {
        return ErrorCode::MALFORMED_FRAME;
    }
    if (frame_size > RPC_FRAME_MAX_TOTAL_SIZE) {
        return ErrorCode::LIMIT_EXCEEDED;
    }

    FrameHeader header;
    header.type = static_cast<MessageType>(data[3]);
    header.flags = data[4];
    header.status = static_cast<RpcStatus>(data[5]);
    header.request_id = load_u64_le(data + 8);
    header.frame_size = frame_size;
    return header;
}

// Decodes and validates one complete unary frame given an already parsed
// header. The read path parses the header once to learn the frame size and
// then decodes the body without re-parsing it.
inline Expected<Frame> decode_frame(const FrameHeader& header, BufferView input) noexcept {
    if (is_stream_message_type(header.type)) {
        return ErrorCode::UNSUPPORTED_FRAME_TYPE;
    }
    if (header.type == MessageType::PING) {
        return ErrorCode::UNSUPPORTED_FRAME_TYPE;
    }
    if ((header.flags & static_cast<std::uint8_t>(FrameFlags::END_STREAM)) != 0U) {
        return ErrorCode::UNSUPPORTED_FRAME_TYPE;
    }
    if (header.frame_size > input.size()) {
        return ErrorCode::TRUNCATED;
    }

    BufferView body =
        input.subview(RPC_FRAME_HEADER_SIZE, header.frame_size - RPC_FRAME_HEADER_SIZE);

    BufferView service_name;
    const Expected<std::size_t> consumed_service =
        decode_length_prefixed(body, RPC_MAX_SERVICE_NAME_LENGTH, service_name);
    if (!consumed_service) {
        return consumed_service.error();
    }
    body = body.drop(consumed_service.value());

    BufferView method_name;
    const Expected<std::size_t> consumed_method =
        decode_length_prefixed(body, RPC_MAX_METHOD_NAME_LENGTH, method_name);
    if (!consumed_method) {
        return consumed_method.error();
    }
    body = body.drop(consumed_method.value());

    if (header.type == MessageType::UNARY_REQUEST &&
        (service_name.empty() || method_name.empty())) {
        return ErrorCode::MALFORMED_FRAME;
    }
    if (body.size() > RPC_FRAME_MAX_PAYLOAD_SIZE) {
        return ErrorCode::LIMIT_EXCEEDED;
    }

    Frame frame;
    frame.header = header;
    frame.encoded = input.first(header.frame_size);
    frame.service_name = service_name;
    frame.method_name = method_name;
    frame.payload = body;
    return frame;
}

// Decodes and validates one complete unary frame.
//
// Streaming frames are recognized but rejected with UNSUPPORTED_FRAME_TYPE so a
// v1 server never misinterprets a future peer and never crashes.
inline Expected<Frame> decode_frame(BufferView input) noexcept {
    const Expected<FrameHeader> parsed_header = decode_frame_header(input);
    if (!parsed_header) {
        return parsed_header.error();
    }
    return decode_frame(parsed_header.value(), input);
}

// Encodes a complete unary frame into output.
//
// The frame size is validated before any byte is written, so a rejected encode
// leaves output untouched.
inline Expected<void> encode_frame(const FrameHeader& header, BufferView service_name,
                                   BufferView method_name, BufferView payload, Buffer& output) {
    if (is_stream_message_type(header.type) || header.type == MessageType::PING) {
        return ErrorCode::UNSUPPORTED_FRAME_TYPE;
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

    const std::size_t total =
        frame_total_size(service_name.size(), method_name.size(), payload.size());
    if (total > RPC_FRAME_MAX_TOTAL_SIZE) {
        return ErrorCode::LIMIT_EXCEEDED;
    }

    FrameHeader encoded_header = header;
    encoded_header.frame_size = static_cast<std::uint32_t>(total);

    const std::size_t start = output.size();
    output.reserve(start + total);
    output.resize(start + RPC_FRAME_HEADER_SIZE);
    append_length_prefixed(service_name, output);
    append_length_prefixed(method_name, output);
    output.append(payload);

    encode_frame_header(encoded_header, output.data() + start);
    return make_ok();
}

}  // namespace tinyrpc::codec

#endif  // TINYRPC_CODEC_FRAME_HPP
