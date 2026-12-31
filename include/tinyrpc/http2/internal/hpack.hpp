#ifndef TINYRPC_HTTP2_HPACK_HPP
#define TINYRPC_HTTP2_HPACK_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::http2 {

struct HeaderField {
    std::string name;
    std::string value;
};

namespace internal {

// HPACK, RFC 7541: the header compression HTTP/2 puts in front of every HEADERS frame.
//
// The decoder is the half that has to be complete, because it reads bytes a peer chose.
// It implements all four field representations, the dynamic table with its eviction, the
// table size update, and Huffman coded strings -- a gRPC client huffman-codes its headers,
// so a decoder without it cannot talk to grpcurl or to Go. The encoder writes one
// representation only: literal without indexing, huffman off, referencing the static
// table where a name is there. Indexing our own replies would buy a few bytes per call and
// cost a table to keep correct; the reply headers gRPC needs are a dozen bytes each.

struct HuffmanCode {
    std::uint32_t code;
    std::uint8_t bits;
};

inline constexpr std::array<HuffmanCode, 256> HUFFMAN_CODES{{
    {0x1ff8U, 13U},    {0x7fffd8U, 23U},   {0xfffffe2U, 28U},  {0xfffffe3U, 28U},
    {0xfffffe4U, 28U}, {0xfffffe5U, 28U},  {0xfffffe6U, 28U},  {0xfffffe7U, 28U},
    {0xfffffe8U, 28U}, {0xffffeaU, 24U},   {0x3ffffffcU, 30U}, {0xfffffe9U, 28U},
    {0xfffffeaU, 28U}, {0x3ffffffdU, 30U}, {0xfffffebU, 28U},  {0xfffffecU, 28U},
    {0xfffffedU, 28U}, {0xfffffeeU, 28U},  {0xfffffefU, 28U},  {0xffffff0U, 28U},
    {0xffffff1U, 28U}, {0xffffff2U, 28U},  {0x3ffffffeU, 30U}, {0xffffff3U, 28U},
    {0xffffff4U, 28U}, {0xffffff5U, 28U},  {0xffffff6U, 28U},  {0xffffff7U, 28U},
    {0xffffff8U, 28U}, {0xffffff9U, 28U},  {0xffffffaU, 28U},  {0xffffffbU, 28U},
    {0x14U, 6U},       {0x3f8U, 10U},      {0x3f9U, 10U},      {0xffaU, 12U},
    {0x1ff9U, 13U},    {0x15U, 6U},        {0xf8U, 8U},        {0x7faU, 11U},
    {0x3faU, 10U},     {0x3fbU, 10U},      {0xf9U, 8U},        {0x7fbU, 11U},
    {0xfaU, 8U},       {0x16U, 6U},        {0x17U, 6U},        {0x18U, 6U},
    {0x0U, 5U},        {0x1U, 5U},         {0x2U, 5U},         {0x19U, 6U},
    {0x1aU, 6U},       {0x1bU, 6U},        {0x1cU, 6U},        {0x1dU, 6U},
    {0x1eU, 6U},       {0x1fU, 6U},        {0x5cU, 7U},        {0xfbU, 8U},
    {0x7ffcU, 15U},    {0x20U, 6U},        {0xffbU, 12U},      {0x3fcU, 10U},
    {0x1ffaU, 13U},    {0x21U, 6U},        {0x5dU, 7U},        {0x5eU, 7U},
    {0x5fU, 7U},       {0x60U, 7U},        {0x61U, 7U},        {0x62U, 7U},
    {0x63U, 7U},       {0x64U, 7U},        {0x65U, 7U},        {0x66U, 7U},
    {0x67U, 7U},       {0x68U, 7U},        {0x69U, 7U},        {0x6aU, 7U},
    {0x6bU, 7U},       {0x6cU, 7U},        {0x6dU, 7U},        {0x6eU, 7U},
    {0x6fU, 7U},       {0x70U, 7U},        {0x71U, 7U},        {0x72U, 7U},
    {0xfcU, 8U},       {0x73U, 7U},        {0xfdU, 8U},        {0x1ffbU, 13U},
    {0x7fff0U, 19U},   {0x1ffcU, 13U},     {0x3ffcU, 14U},     {0x22U, 6U},
    {0x7ffdU, 15U},    {0x3U, 5U},         {0x23U, 6U},        {0x4U, 5U},
    {0x24U, 6U},       {0x5U, 5U},         {0x25U, 6U},        {0x26U, 6U},
    {0x27U, 6U},       {0x6U, 5U},         {0x74U, 7U},        {0x75U, 7U},
    {0x28U, 6U},       {0x29U, 6U},        {0x2aU, 6U},        {0x7U, 5U},
    {0x2bU, 6U},       {0x76U, 7U},        {0x2cU, 6U},        {0x8U, 5U},
    {0x9U, 5U},        {0x2dU, 6U},        {0x77U, 7U},        {0x78U, 7U},
    {0x79U, 7U},       {0x7aU, 7U},        {0x7bU, 7U},        {0x7ffeU, 15U},
    {0x7fcU, 11U},     {0x3ffdU, 14U},     {0x1ffdU, 13U},     {0xffffffcU, 28U},
    {0xfffe6U, 20U},   {0x3fffd2U, 22U},   {0xfffe7U, 20U},    {0xfffe8U, 20U},
    {0x3fffd3U, 22U},  {0x3fffd4U, 22U},   {0x3fffd5U, 22U},   {0x7fffd9U, 23U},
    {0x3fffd6U, 22U},  {0x7fffdaU, 23U},   {0x7fffdbU, 23U},   {0x7fffdcU, 23U},
    {0x7fffddU, 23U},  {0x7fffdeU, 23U},   {0xffffebU, 24U},   {0x7fffdfU, 23U},
    {0xffffecU, 24U},  {0xffffedU, 24U},   {0x3fffd7U, 22U},   {0x7fffe0U, 23U},
    {0xffffeeU, 24U},  {0x7fffe1U, 23U},   {0x7fffe2U, 23U},   {0x7fffe3U, 23U},
    {0x7fffe4U, 23U},  {0x1fffdcU, 21U},   {0x3fffd8U, 22U},   {0x7fffe5U, 23U},
    {0x3fffd9U, 22U},  {0x7fffe6U, 23U},   {0x7fffe7U, 23U},   {0xffffefU, 24U},
    {0x3fffdaU, 22U},  {0x1fffddU, 21U},   {0xfffe9U, 20U},    {0x3fffdbU, 22U},
    {0x3fffdcU, 22U},  {0x7fffe8U, 23U},   {0x7fffe9U, 23U},   {0x1fffdeU, 21U},
    {0x7fffeaU, 23U},  {0x3fffddU, 22U},   {0x3fffdeU, 22U},   {0xfffff0U, 24U},
    {0x1fffdfU, 21U},  {0x3fffdfU, 22U},   {0x7fffebU, 23U},   {0x7fffecU, 23U},
    {0x1fffe0U, 21U},  {0x1fffe1U, 21U},   {0x3fffe0U, 22U},   {0x1fffe2U, 21U},
    {0x7fffedU, 23U},  {0x3fffe1U, 22U},   {0x7fffeeU, 23U},   {0x7fffefU, 23U},
    {0xfffeaU, 20U},   {0x3fffe2U, 22U},   {0x3fffe3U, 22U},   {0x3fffe4U, 22U},
    {0x7ffff0U, 23U},  {0x3fffe5U, 22U},   {0x3fffe6U, 22U},   {0x7ffff1U, 23U},
    {0x3ffffe0U, 26U}, {0x3ffffe1U, 26U},  {0xfffebU, 20U},    {0x7fff1U, 19U},
    {0x3fffe7U, 22U},  {0x7ffff2U, 23U},   {0x3fffe8U, 22U},   {0x1ffffecU, 25U},
    {0x3ffffe2U, 26U}, {0x3ffffe3U, 26U},  {0x3ffffe4U, 26U},  {0x7ffffdeU, 27U},
    {0x7ffffdfU, 27U}, {0x3ffffe5U, 26U},  {0xfffff1U, 24U},   {0x1ffffedU, 25U},
    {0x7fff2U, 19U},   {0x1fffe3U, 21U},   {0x3ffffe6U, 26U},  {0x7ffffe0U, 27U},
    {0x7ffffe1U, 27U}, {0x3ffffe7U, 26U},  {0x7ffffe2U, 27U},  {0xfffff2U, 24U},
    {0x1fffe4U, 21U},  {0x1fffe5U, 21U},   {0x3ffffe8U, 26U},  {0x3ffffe9U, 26U},
    {0xffffffdU, 28U}, {0x7ffffe3U, 27U},  {0x7ffffe4U, 27U},  {0x7ffffe5U, 27U},
    {0xfffecU, 20U},   {0xfffff3U, 24U},   {0xfffedU, 20U},    {0x1fffe6U, 21U},
    {0x3fffe9U, 22U},  {0x1fffe7U, 21U},   {0x1fffe8U, 21U},   {0x7ffff3U, 23U},
    {0x3fffeaU, 22U},  {0x3fffebU, 22U},   {0x1ffffeeU, 25U},  {0x1ffffefU, 25U},
    {0xfffff4U, 24U},  {0xfffff5U, 24U},   {0x3ffffeaU, 26U},  {0x7ffff4U, 23U},
    {0x3ffffebU, 26U}, {0x7ffffe6U, 27U},  {0x3ffffecU, 26U},  {0x3ffffedU, 26U},
    {0x7ffffe7U, 27U}, {0x7ffffe8U, 27U},  {0x7ffffe9U, 27U},  {0x7ffffeaU, 27U},
    {0x7ffffebU, 27U}, {0xffffffeU, 28U},  {0x7ffffecU, 27U},  {0x7ffffedU, 27U},
    {0x7ffffeeU, 27U}, {0x7ffffefU, 27U},  {0x7fffff0U, 27U},  {0x3ffffeeU, 26U},
}};

inline constexpr std::array<std::pair<std::string_view, std::string_view>, 61> STATIC_TABLE{{
    {":authority", ""},
    {":method", "GET"},
    {":method", "POST"},
    {":path", "/"},
    {":path", "/index.html"},
    {":scheme", "http"},
    {":scheme", "https"},
    {":status", "200"},
    {":status", "204"},
    {":status", "206"},
    {":status", "304"},
    {":status", "400"},
    {":status", "404"},
    {":status", "500"},
    {"accept-charset", ""},
    {"accept-encoding", "gzip, deflate"},
    {"accept-language", ""},
    {"accept-ranges", ""},
    {"accept", ""},
    {"access-control-allow-origin", ""},
    {"age", ""},
    {"allow", ""},
    {"authorization", ""},
    {"cache-control", ""},
    {"content-disposition", ""},
    {"content-encoding", ""},
    {"content-language", ""},
    {"content-length", ""},
    {"content-location", ""},
    {"content-range", ""},
    {"content-type", ""},
    {"cookie", ""},
    {"date", ""},
    {"etag", ""},
    {"expect", ""},
    {"expires", ""},
    {"from", ""},
    {"host", ""},
    {"if-match", ""},
    {"if-modified-since", ""},
    {"if-none-match", ""},
    {"if-range", ""},
    {"if-unmodified-since", ""},
    {"last-modified", ""},
    {"link", ""},
    {"location", ""},
    {"max-forwards", ""},
    {"proxy-authenticate", ""},
    {"proxy-authorization", ""},
    {"range", ""},
    {"referer", ""},
    {"refresh", ""},
    {"retry-after", ""},
    {"server", ""},
    {"set-cookie", ""},
    {"strict-transport-security", ""},
    {"transfer-encoding", ""},
    {"user-agent", ""},
    {"vary", ""},
    {"via", ""},
    {"www-authenticate", ""},
}};

// One decoded header field. Kept as strings rather than views into the block: the block
// arrives in fragments that are consumed as they are parsed.

namespace detail {

// RFC 7541 section 5.1: an integer with an N bit prefix, spilling into continuation bytes
// while the top bit of each byte is set. Every length and index in the format is one of
// these.
inline Expected<std::uint32_t> decode_integer(BufferView bytes, std::size_t& offset,
                                              unsigned prefix_bits) {
    if (offset >= bytes.size()) {
        return ErrorCode::HTTP2_COMPRESSION_ERROR;
    }
    const unsigned mask = (1U << prefix_bits) - 1U;
    std::uint32_t value = bytes[offset] & mask;
    ++offset;
    if (value < mask) {
        return value;
    }
    unsigned shift = 0;
    for (;;) {
        if (offset >= bytes.size()) {
            return ErrorCode::HTTP2_COMPRESSION_ERROR;
        }
        const std::uint8_t byte = bytes[offset];
        ++offset;
        // The format allows arbitrary length in theory; a value that would not fit the
        // 32 bit fields the callers store it in is a compression error, not a truncation.
        if (shift > 28) {
            return ErrorCode::HTTP2_COMPRESSION_ERROR;
        }
        value += static_cast<std::uint32_t>(byte & 0x7FU) << shift;
        if ((byte & 0x80U) == 0) {
            return value;
        }
        shift += 7;
    }
}

inline void append_integer(std::string& out, std::uint32_t value, unsigned prefix_bits,
                           std::uint8_t first_byte) {
    const unsigned mask = (1U << prefix_bits) - 1U;
    if (value < mask) {
        out.push_back(static_cast<char>(first_byte | static_cast<std::uint8_t>(value)));
        return;
    }
    out.push_back(static_cast<char>(first_byte | static_cast<std::uint8_t>(mask)));
    value -= mask;
    while (value >= 0x80U) {
        out.push_back(static_cast<char>((value & 0x7FU) | 0x80U));
        value >>= 7U;
    }
    out.push_back(static_cast<char>(value));
}

// The canonical code table turned into a lookup: (bits << 32) | code -> symbol. Built once
// for the process. Symbol 256 is EOS and is in the table on purpose, so a block that ends
// inside a run of ones decodes to an error instead of a plausible string.
inline const std::unordered_map<std::uint64_t, std::uint16_t>& huffman_lookup() {
    static const std::unordered_map<std::uint64_t, std::uint16_t> lookup = [] {
        std::unordered_map<std::uint64_t, std::uint16_t> map;
        map.reserve(HUFFMAN_CODES.size() + 1);
        for (std::size_t symbol = 0; symbol < HUFFMAN_CODES.size(); ++symbol) {
            const HuffmanCode entry = HUFFMAN_CODES[symbol];
            map.emplace((static_cast<std::uint64_t>(entry.bits) << 32U) | entry.code,
                        static_cast<std::uint16_t>(symbol));
        }
        map.emplace((static_cast<std::uint64_t>(30) << 32U) | 0x3FFFFFFFU, 256);
        return map;
    }();
    return lookup;
}

inline Expected<std::string> huffman_decode(BufferView bytes) {
    const auto& lookup = huffman_lookup();
    std::string out;
    out.reserve(bytes.size());
    std::uint64_t code = 0;
    unsigned bits = 0;
    for (const std::uint8_t byte : bytes) {
        for (int shift = 7; shift >= 0; --shift) {
            code = (code << 1U) | ((byte >> shift) & 1U);
            ++bits;
            if (bits > 30) {
                return ErrorCode::HTTP2_COMPRESSION_ERROR;
            }
            const auto found = lookup.find((static_cast<std::uint64_t>(bits) << 32U) | code);
            if (found == lookup.end()) {
                continue;
            }
            if (found->second == 256) {
                return ErrorCode::HTTP2_COMPRESSION_ERROR;
            }
            out.push_back(static_cast<char>(found->second));
            code = 0;
            bits = 0;
        }
    }
    // The block ends on a byte boundary, so what is left is at most seven bits of padding
    // and it must be all ones: a shorter code would mean the encoder cut a symbol in half.
    if (bits > 7) {
        return ErrorCode::HTTP2_COMPRESSION_ERROR;
    }
    if (bits > 0 && code != ((static_cast<std::uint64_t>(1) << bits) - 1U)) {
        return ErrorCode::HTTP2_COMPRESSION_ERROR;
    }
    return out;
}

// A string literal: the high bit says huffman, the low seven are the length.
inline Expected<std::string> decode_string(BufferView bytes, std::size_t& offset) {
    if (offset >= bytes.size()) {
        return ErrorCode::HTTP2_COMPRESSION_ERROR;
    }
    const bool huffman = (bytes[offset] & 0x80U) != 0;
    const auto length = decode_integer(bytes, offset, 7);
    if (!length.has_value()) {
        return length.error();
    }
    if (length.value() > bytes.size() - offset) {
        return ErrorCode::HTTP2_COMPRESSION_ERROR;
    }
    const BufferView literal = bytes.subview(offset, length.value());
    offset += length.value();
    if (!huffman) {
        return std::string(literal.as_string_view());
    }
    return huffman_decode(literal);
}

inline void encode_string(std::string& out, std::string_view text) {
    append_integer(out, static_cast<std::uint32_t>(text.size()), 7, 0);
    out.append(text);
}

// The static table's first index for a name. Name only, because that is the one lookup the
// encoder does; 61 entries make a linear scan cheaper than a map.
inline Expected<std::uint32_t> static_index_for_name(std::string_view name) {
    for (std::size_t index = 0; index < STATIC_TABLE.size(); ++index) {
        if (STATIC_TABLE[index].first == name) {
            return static_cast<std::uint32_t>(index + 1);
        }
    }
    return ErrorCode::NOT_FOUND;
}

inline Expected<std::uint32_t> static_index_for(std::string_view name, std::string_view value) {
    for (std::size_t index = 0; index < STATIC_TABLE.size(); ++index) {
        const auto& [entry_name, entry_value] = STATIC_TABLE[index];
        if (entry_name == name && entry_value == value) {
            return static_cast<std::uint32_t>(index + 1);
        }
    }
    return ErrorCode::NOT_FOUND;
}

}  // namespace detail

// Per connection decoder state: the dynamic table and the size a peer's SETTINGS allow.
class HpackDecoder {
public:
    explicit HpackDecoder(std::size_t max_table_size = HTTP2_HEADER_TABLE_SIZE)
        : max_size_(max_table_size), initial_max_size_(max_table_size) {}

    // The peer's SETTINGS_HEADER_TABLE_SIZE: the largest table it may ask us to keep. A size
    // update inside a header block can only go down from here, and lowering this one evicts
    // whatever no longer fits, so the table never exceeds a budget the peer named.
    void set_max_table_size(std::size_t size) noexcept {
        max_size_ = size;
        if (table_size_ > max_size_) {
            evict_to_fit(0);
        }
    }

    std::size_t max_table_size() const noexcept { return max_size_; }

    std::size_t table_size() const noexcept { return table_size_; }

    std::size_t table_entry_count() const noexcept { return dynamic_.size(); }

    // Back to the state a freshly constructed decoder is in. The table size a peer's header
    // block asked for with a size update is a fact about that connection, not about this
    // object: a client that keeps one decoder across a reconnect would enforce the ceiling the
    // last peer picked on the next one, and refuse a peer announcing a table its own connection
    // allows with HTTP2_COMPRESSION_ERROR. The entries go with the ceiling, because the next
    // peer will never reference an entry the closed connection put there.
    void reset() noexcept {
        max_size_ = initial_max_size_;
        table_size_ = 0;
        dynamic_.clear();
    }

    // Decodes one complete header block -- every HEADERS plus CONTINUATION fragment
    // already concatenated -- into the field list it names.
    Expected<std::vector<HeaderField>> decode(BufferView block) {
        std::vector<HeaderField> fields;
        std::size_t offset = 0;
        while (offset < block.size()) {
            const std::uint8_t first = block[offset];
            if ((first & 0x80U) != 0) {
                const auto index = detail::decode_integer(block, offset, 7);
                if (!index.has_value()) {
                    return index.error();
                }
                const auto field = lookup(index.value());
                if (!field.has_value()) {
                    return field.error();
                }
                if (!accept(fields, field.value().name, field.value().value)) {
                    return ErrorCode::LIMIT_EXCEEDED;
                }
                continue;
            }
            if ((first & 0xE0U) == 0x20U) {
                // Dynamic table size update: the peer is telling us how much of the table
                // it will use from here on. RFC 7541 section 6.3 gives this representation
                // the `001xxxxx` prefix, so the whole top three bits have to be compared:
                // testing bit 5 alone also matches `01xxxxxx`, which is a literal with
                // incremental indexing whose six bit name index happens to be 32 or more.
                // grpc-go sends `user-agent` (static index 58) as 0x7a and used to be
                // decoded as a resize, after which the rest of the block fell out of sync.
                const auto size = detail::decode_integer(block, offset, 5);
                if (!size.has_value()) {
                    return size.error();
                }
                if (size.value() > max_size_) {
                    return ErrorCode::HTTP2_COMPRESSION_ERROR;
                }
                max_size_ = size.value();
                evict_to_fit(0);
                continue;
            }
            const bool incremental = (first & 0x40U) != 0;
            const unsigned prefix = incremental ? 6U : 4U;
            const auto name_index = detail::decode_integer(block, offset, prefix);
            if (!name_index.has_value()) {
                return name_index.error();
            }
            std::string name;
            if (name_index.value() == 0) {
                const auto literal = detail::decode_string(block, offset);
                if (!literal.has_value()) {
                    return literal.error();
                }
                name = literal.value();
            } else {
                const auto field = lookup(name_index.value());
                if (!field.has_value()) {
                    return field.error();
                }
                name = field.value().name;
            }
            const auto value = detail::decode_string(block, offset);
            if (!value.has_value()) {
                return value.error();
            }
            if (!accept(fields, name, value.value())) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
            if (incremental) {
                insert(std::move(name), value.value());
            }
        }
        return fields;
    }

private:
    struct Entry {
        std::string name;
        std::string value;
    };

    static std::size_t entry_size(std::size_t name, std::size_t value) noexcept {
        // RFC 7541 section 4.1: 32 bytes of overhead per entry, on top of the strings.
        return name + value + 32U;
    }

    // Appends one field to the decoded list, refusing it when the list has already reached
    // its count or size budget. Both the indexed and the literal form go through here, so
    // there is a single place where a peer can make our reply grow.
    static bool accept(std::vector<HeaderField>& fields, std::string_view name,
                       std::string_view value) noexcept {
        if (fields.size() >= HTTP2_MAX_HEADER_COUNT) {
            return false;
        }
        // The budget counts the decoded list, not the compressed block: an attacker picks
        // the compression ratio, so only the expanded size says anything.
        std::size_t used = entry_size(name.size(), value.size());
        for (const HeaderField& field : fields) {
            used += entry_size(field.name.size(), field.value.size());
        }
        if (used > HTTP2_MAX_HEADER_LIST_SIZE) {
            return false;
        }
        fields.push_back(HeaderField{std::string(name), std::string(value)});
        return true;
    }

    Expected<HeaderField> lookup(std::uint32_t index) const {
        if (index == 0) {
            return ErrorCode::HTTP2_COMPRESSION_ERROR;
        }
        if (index <= STATIC_TABLE.size()) {
            const auto& [name, value] = STATIC_TABLE[index - 1];
            return HeaderField{std::string(name), std::string(value)};
        }
        const std::size_t dynamic_index = index - STATIC_TABLE.size() - 1;
        if (dynamic_index >= dynamic_.size()) {
            return ErrorCode::HTTP2_COMPRESSION_ERROR;
        }
        return HeaderField{dynamic_[dynamic_index].name, dynamic_[dynamic_index].value};
    }

    void evict_to_fit(std::size_t incoming) noexcept {
        while (table_size_ + incoming > max_size_ && !dynamic_.empty()) {
            table_size_ -= entry_size(dynamic_.back().name.size(), dynamic_.back().value.size());
            dynamic_.pop_back();
        }
    }

    void insert(std::string name, std::string value) {
        const std::size_t size = entry_size(name.size(), value.size());
        // An entry larger than the whole table is legal: it empties the table and is not
        // stored, which is what the RFC asks for rather than an error.
        if (size > max_size_) {
            dynamic_.clear();
            table_size_ = 0;
            return;
        }
        evict_to_fit(size);
        table_size_ += size;
        dynamic_.insert(dynamic_.begin(), Entry{std::move(name), std::move(value)});
    }

    // Newest first, so index 62 is dynamic_[0].
    std::vector<Entry> dynamic_;
    std::size_t max_size_ = HTTP2_HEADER_TABLE_SIZE;
    std::size_t table_size_ = 0;
    // The budget the constructor named, so reset() restores it rather than assuming the default.
    std::size_t initial_max_size_ = HTTP2_HEADER_TABLE_SIZE;
};

// The encoder. Stateless on purpose: nothing it writes needs a table on the other side, so
// there is no state to get out of step with the peer's.
class HpackEncoder {
public:
    std::string encode(const std::vector<std::pair<std::string, std::string>>& headers) const {
        std::string out;
        for (const auto& [name, value] : headers) {
            const auto exact = detail::static_index_for(name, value);
            if (exact.has_value()) {
                detail::append_integer(out, exact.value(), 7, 0x80U);
                continue;
            }
            const auto by_name = detail::static_index_for_name(name);
            // Literal without indexing: 0000 prefix, so a decoder that keeps a table adds
            // nothing and a peer cannot make our replies grow its memory.
            if (by_name.has_value() && by_name.value() < 15) {
                detail::append_integer(out, by_name.value(), 4, 0x00U);
            } else {
                out.push_back(static_cast<char>(0x00));
                detail::encode_string(out, name);
            }
            detail::encode_string(out, value);
        }
        return out;
    }
};

}  // namespace internal

}  // namespace tinyrpc::http2

#endif  // TINYRPC_HTTP2_HPACK_HPP