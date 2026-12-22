#ifndef TINYRPC_UTIL_BASE64_HPP
#define TINYRPC_UTIL_BASE64_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc {

// Base64, standard alphabet and padding (RFC 4648 section 4), which is what a `-bin` header
// carries: the suffix is the gRPC convention for "these bytes are base64 so that a value which
// is not text can travel in a header field", and every peer that sends one encodes it here.
//
// Base64 is not encryption and this is not a codec with options: there is one alphabet, one
// padding rule and one canonical form. A value that decodes to different bytes depending on
// how forgiving the reader is has no place in a protocol, so the reader is strict about the
// alphabet and lenient only about padding, which is unambiguous either way.

inline std::string base64_encode(BufferView bytes) {
    static constexpr char ALPHABET[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const std::string_view input = bytes.as_string_view();
    std::string out;
    out.reserve(((input.size() + 2U) / 3U) * 4U);
    std::size_t index = 0;
    for (; index + 3U <= input.size(); index += 3U) {
        const auto group =
            (static_cast<std::uint32_t>(static_cast<unsigned char>(input[index])) << 16U) |
            (static_cast<std::uint32_t>(static_cast<unsigned char>(input[index + 1U])) << 8U) |
            static_cast<std::uint32_t>(static_cast<unsigned char>(input[index + 2U]));
        out.push_back(ALPHABET[(group >> 18U) & 0x3FU]);
        out.push_back(ALPHABET[(group >> 12U) & 0x3FU]);
        out.push_back(ALPHABET[(group >> 6U) & 0x3FU]);
        out.push_back(ALPHABET[group & 0x3FU]);
    }
    const std::size_t remaining = input.size() - index;
    if (remaining == 0) {
        return out;
    }
    std::uint32_t group = static_cast<std::uint32_t>(static_cast<unsigned char>(input[index]))
                          << 16U;
    if (remaining == 2) {
        group |= static_cast<std::uint32_t>(static_cast<unsigned char>(input[index + 1U])) << 8U;
    }
    out.push_back(ALPHABET[(group >> 18U) & 0x3FU]);
    out.push_back(ALPHABET[(group >> 12U) & 0x3FU]);
    out.push_back(remaining == 2 ? ALPHABET[(group >> 6U) & 0x3FU] : '=');
    out.push_back('=');
    return out;
}

// The value one character stands for, or -1 when it is not in the alphabet.
inline int base64_value(char character) noexcept {
    if (character >= 'A' && character <= 'Z') {
        return character - 'A';
    }
    if (character >= 'a' && character <= 'z') {
        return character - 'a' + 26;
    }
    if (character >= '0' && character <= '9') {
        return character - '0' + 52;
    }
    if (character == '+') {
        return 62;
    }
    if (character == '/') {
        return 63;
    }
    return -1;
}

// Decodes `text`, refusing to produce more than `max_bytes`. The bound is the caller's because
// the value arrives from a peer: how large an encoding may become is the peer's choice, and a
// reader that allocates first and checks later has already let that choice be an allocation.
//
// INVALID_ARGUMENT for anything that is not base64 -- a character outside the alphabet, data
// after the padding, padding of the wrong length, or trailing bits that are not zero, the last
// of which keeps "one value, one byte string" true -- and LIMIT_EXCEEDED when the answer would
// pass the bound.
inline Expected<Buffer> base64_decode(std::string_view text, std::size_t max_bytes) {
    std::string decoded;
    decoded.reserve(((text.size() + 3U) / 4U) * 3U);
    std::uint32_t accumulator = 0;
    int bits = 0;
    std::size_t symbols = 0;
    std::size_t padding = 0;
    for (const char character : text) {
        // Whitespace is not base64 either, but a header value folded by a well meaning proxy is
        // still the value's bytes, and dropping the space is unambiguous where dropping a
        // character of the alphabet would not be.
        if (character == ' ' || character == '\t') {
            continue;
        }
        if (character == '=') {
            ++padding;
            continue;
        }
        if (padding != 0) {
            return ErrorCode::INVALID_ARGUMENT;  // data after the padding
        }
        const int value = base64_value(character);
        if (value < 0) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        accumulator = (accumulator << 6U) | static_cast<std::uint32_t>(value);
        bits += 6;
        ++symbols;
        if (bits >= 8) {
            bits -= 8;
            if (decoded.size() >= max_bytes) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
            decoded.push_back(
                static_cast<char>((accumulator >> static_cast<unsigned>(bits)) & 0xFFU));
        }
    }
    const std::size_t remainder = symbols % 4U;
    if (remainder == 1U) {
        return ErrorCode::INVALID_ARGUMENT;  // one symbol carries six bits, which is no byte
    }
    const std::size_t expected_padding = (4U - remainder) % 4U;
    // Zero padding is accepted as well: the symbol count already says how many bytes are there,
    // so a peer that omits the '=' is unambitious rather than ambiguous. A value padded to
    // something other than the whole group is not read, since that leaves the reader to decide
    // whether the group was meant to be longer.
    if (padding != 0 && padding != expected_padding) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    if (bits != 0 && (accumulator & ((1U << static_cast<unsigned>(bits)) - 1U)) != 0) {
        return ErrorCode::INVALID_ARGUMENT;  // the leftover high bits of a short group are not zero
    }
    Buffer out;
    out.append(BufferView(decoded));
    return out;
}

}  // namespace tinyrpc

#endif  // TINYRPC_UTIL_BASE64_HPP
