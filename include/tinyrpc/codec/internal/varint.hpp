#ifndef TINYRPC_CODEC_VARINT_HPP
#define TINYRPC_CODEC_VARINT_HPP

#include <cstddef>
#include <cstdint>

#include "tinyrpc/codec/internal/zigzag.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::codec::internal {

// Number of bytes required to encode value as a varint.
inline constexpr std::size_t varint_encoded_size(std::uint64_t value) noexcept {
    std::size_t size = 1;
    while (value >= 0x80ULL) {
        value >>= 7;
        ++size;
    }
    return size;
}

// Encodes value into output. Returns the number of bytes written, or 0 when the
// destination is too small or null.
inline std::size_t encode_varint(std::uint64_t value, std::uint8_t* output,
                                 std::size_t capacity) noexcept {
    if (output == nullptr) {
        return 0;
    }
    std::size_t written = 0;
    while (value >= 0x80ULL) {
        if (written >= capacity) {
            return 0;
        }
        output[written++] = static_cast<std::uint8_t>(value & 0x7FULL) | 0x80U;
        value >>= 7;
    }
    if (written >= capacity) {
        return 0;
    }
    output[written++] = static_cast<std::uint8_t>(value);
    return written;
}

// Decodes one varint. Returns the number of consumed bytes.
//
// Failure modes:
//   TRUNCATED       the view ended before the terminator bit was seen
//   MALFORMED_VARINT more than VARINT_MAX_ENCODED_BYTES continuation bytes
//   VALUE_OVERFLOW  the tenth byte carries bits outside a 64 bit value
inline Expected<std::size_t> decode_varint(BufferView input, std::uint64_t& value) noexcept {
    const std::size_t limit =
        input.size() < VARINT_MAX_ENCODED_BYTES ? input.size() : VARINT_MAX_ENCODED_BYTES;
    std::uint64_t result = 0;
    for (std::size_t index = 0; index < limit; ++index) {
        const std::uint8_t byte = input[index];
        if (index == VARINT_MAX_ENCODED_BYTES - 1 && (byte & 0x7FU) > 0x01U) {
            return ErrorCode::VALUE_OVERFLOW;
        }
        result |= static_cast<std::uint64_t>(byte & 0x7FU) << (7U * index);
        if ((byte & 0x80U) == 0U) {
            value = result;
            return index + 1;
        }
    }
    if (limit < VARINT_MAX_ENCODED_BYTES) {
        return ErrorCode::TRUNCATED;
    }
    return ErrorCode::MALFORMED_VARINT;
}

inline void append_varint(std::uint64_t value, Buffer& output) {
    std::uint8_t scratch[VARINT_MAX_ENCODED_BYTES] = {};
    const std::size_t written = encode_varint(value, scratch, sizeof(scratch));
    output.append(scratch, written);
}

// Signed integers travel as ZigZag + Varint.
inline Expected<std::size_t> decode_sint32(BufferView input, std::int32_t& value) noexcept {
    std::uint64_t raw = 0;
    const Expected<std::size_t> consumed = decode_varint(input, raw);
    if (!consumed) {
        return consumed.error();
    }
    if (raw > 0xFFFFFFFFULL) {
        return ErrorCode::VALUE_OVERFLOW;
    }
    value = zigzag_decode(static_cast<std::uint32_t>(raw));
    return consumed.value();
}

inline void append_sint32(std::int32_t value, Buffer& output) {
    append_varint(zigzag_encode(value), output);
}

inline Expected<std::size_t> decode_sint64(BufferView input, std::int64_t& value) noexcept {
    std::uint64_t raw = 0;
    const Expected<std::size_t> consumed = decode_varint(input, raw);
    if (!consumed) {
        return consumed.error();
    }
    value = zigzag_decode(raw);
    return consumed.value();
}

inline void append_sint64(std::int64_t value, Buffer& output) {
    append_varint(zigzag_encode(value), output);
}

// Length prefixed byte string: varint length followed by the raw bytes.
// max_length guards against hostile length prefixes before any allocation.
inline Expected<std::size_t> decode_length_prefixed(BufferView input, std::size_t max_length,
                                                    BufferView& value) noexcept {
    std::uint64_t length = 0;
    const Expected<std::size_t> consumed = decode_varint(input, length);
    if (!consumed) {
        return consumed.error();
    }
    if (length > max_length) {
        return ErrorCode::LIMIT_EXCEEDED;
    }
    const std::size_t prefix_size = consumed.value();
    const std::size_t remaining = input.size() - prefix_size;
    const std::size_t value_size = static_cast<std::size_t>(length);
    if (value_size > remaining) {
        return ErrorCode::TRUNCATED;
    }
    value = input.subview(prefix_size, value_size);
    return prefix_size + value_size;
}

inline void append_length_prefixed(BufferView value, Buffer& output) {
    append_varint(value.size(), output);
    output.append(value);
}

}  // namespace tinyrpc::codec::internal

#endif  // TINYRPC_CODEC_VARINT_HPP
