#ifndef TINYRPC_UTIL_INTERNAL_UTF8_HPP
#define TINYRPC_UTIL_INTERNAL_UTF8_HPP

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace tinyrpc::util::internal::utf8 {

// Length of the well formed UTF-8 sequence that starts at `text[index]`, or 0 when the bytes
// there are not one: a continuation byte with no lead, an overlong encoding, a surrogate (UTF-8
// has no encoding for one), a code point above U+10FFFF, or a sequence the buffer cuts short.
//
// The accept set is the strict one a JSON parser applies to the text between its quotes (RFC
// 8259 points at RFC 3629), so a string validated here can be written out as JSON text as is.
// A caller that copies sequences whole never inspects the tail of a longer character on its
// own, which is what keeps a two byte letter from being reported as two bad bytes.
inline std::size_t sequence_length(std::string_view text, std::size_t index) noexcept {
    if (index >= text.size()) {
        return 0;
    }
    const auto byte = [&text](std::size_t at) { return static_cast<std::uint8_t>(text[at]); };
    const std::uint8_t lead = byte(index);
    if (lead < 0x80U) {
        return 1;
    }
    std::size_t length = 0;
    std::uint32_t code_point = 0;
    std::uint32_t minimum = 0;
    if ((lead & 0xE0U) == 0xC0U) {
        length = 2;
        code_point = lead & 0x1FU;
        minimum = 0x80U;
    } else if ((lead & 0xF0U) == 0xE0U) {
        length = 3;
        code_point = lead & 0x0FU;
        minimum = 0x800U;
    } else if ((lead & 0xF8U) == 0xF0U) {
        length = 4;
        code_point = lead & 0x07U;
        minimum = 0x10000U;
    } else {
        // A continuation byte where a lead belongs, or one of the five and six byte forms.
        return 0;
    }
    if (length > text.size() - index) {
        return 0;
    }
    for (std::size_t offset = 1; offset < length; ++offset) {
        const std::uint8_t next = byte(index + offset);
        if ((next & 0xC0U) != 0x80U) {
            return 0;
        }
        code_point = (code_point << 6U) | (next & 0x3FU);
    }
    if (code_point < minimum || code_point > 0x10FFFFU) {
        return 0;
    }
    if (code_point >= 0xD800U && code_point <= 0xDFFFU) {
        return 0;
    }
    return length;
}

// Whether every byte of `text` belongs to a well formed sequence. An empty string is valid.
inline bool is_valid(std::string_view text) noexcept {
    std::size_t index = 0;
    while (index < text.size()) {
        const std::size_t length = sequence_length(text, index);
        if (length == 0) {
            return false;
        }
        index += length;
    }
    return true;
}

}  // namespace tinyrpc::util::internal::utf8

#endif  // TINYRPC_UTIL_INTERNAL_UTF8_HPP
