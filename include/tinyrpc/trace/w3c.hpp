#ifndef TINYRPC_TRACE_W3C_HPP
#define TINYRPC_TRACE_W3C_HPP

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "tinyrpc/codec/frame.hpp"

namespace tinyrpc::trace {

// W3C Trace Context, which is what a hop that has never heard of this framework can read.
// The native frame already carries the same ids in binary form, but only a peer built from
// these headers speaks that block: a gateway, a grpc-go service or an HTTP/1 proxy joins the
// trace through `traceparent` or not at all.
//
// A value that does not parse is not an error. The specification says to treat it as no
// context, and a call refused because a caller sent a malformed tracing header would be a
// stranger ending the request than the traced one it replaced -- so every parse failure here
// is a nullopt, and the caller of a call is never told about it.
inline constexpr std::string_view TRACEPARENT_HEADER = "traceparent";
inline constexpr std::string_view TRACESTATE_HEADER = "tracestate";

// `00-<32 hex>-<16 hex>-<2 hex>`, lowercase hex only.
inline constexpr std::size_t TRACEPARENT_SIZE = 55;
// The specification's own ceiling for the vendor state that rides beside the parent.
inline constexpr std::size_t TRACESTATE_MAX_SIZE = 512;

// The caller's side of one hop: the trace it belongs to, the span that made the call -- which
// is the parent of the span the receiver will create -- and whether the receiver should
// record it. `tracestate` is carried verbatim and never interpreted, because its meaning
// belongs to the vendors whose keys it holds.
struct TraceParent {
    codec::TraceId trace_id{};
    std::uint64_t span_id = 0;
    bool sampled = true;
    std::string tracestate;

    // An all zero id is what "no trace" and "no span" look like, so a pair carrying one is
    // not a context: injecting it would stamp the receiver with ids no collector accepts.
    bool valid() const noexcept;
};

namespace detail {

constexpr bool is_lower_hex(char value) noexcept {
    return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
}

constexpr std::uint8_t hex_nibble(char value) noexcept {
    return value <= '9' ? static_cast<std::uint8_t>(value - '0')
                        : static_cast<std::uint8_t>(value - 'a' + 10);
}

// Lowercase only: the specification allows no other spelling, and accepting an uppercase one
// would put a value on the wire that the next hop is entitled to refuse.
inline bool decode_hex(std::string_view text, std::uint8_t* out, std::size_t count) noexcept {
    if (text.size() != count * 2) {
        return false;
    }
    for (std::size_t index = 0; index < count; ++index) {
        const char high = text[index * 2];
        const char low = text[index * 2 + 1];
        if (!is_lower_hex(high) || !is_lower_hex(low)) {
            return false;
        }
        out[index] = static_cast<std::uint8_t>((hex_nibble(high) << 4) | hex_nibble(low));
    }
    return true;
}

inline char hex_digit(std::uint8_t nibble) noexcept {
    return static_cast<char>(nibble < 10 ? '0' + nibble : 'a' + (nibble - 10));
}

inline void append_hex(std::string& out, const std::uint8_t* bytes, std::size_t count) {
    for (std::size_t index = 0; index < count; ++index) {
        out.push_back(hex_digit(static_cast<std::uint8_t>(bytes[index] >> 4)));
        out.push_back(hex_digit(static_cast<std::uint8_t>(bytes[index] & 0x0FU)));
    }
}

// A header name is case insensitive on both transports this framework speaks, and a header
// list is a vector either way, so the two helpers below let one implementation read a
// `std::pair` list and an `http2::HeaderField` list without either side including the other.
inline bool equals_ignore_case(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.size(); ++index) {
        char left_char = left[index];
        char right_char = right[index];
        if (left_char >= 'A' && left_char <= 'Z') {
            left_char = static_cast<char>(left_char - 'A' + 'a');
        }
        if (right_char >= 'A' && right_char <= 'Z') {
            right_char = static_cast<char>(right_char - 'A' + 'a');
        }
        if (left_char != right_char) {
            return false;
        }
    }
    return true;
}

template <class Entry>
auto entry_name(const Entry& entry, int) -> decltype(std::string_view(entry.name)) {
    return std::string_view(entry.name);
}

template <class Entry>
auto entry_name(const Entry& entry, long) -> decltype(std::string_view(entry.first)) {
    return std::string_view(entry.first);
}

template <class Entry>
std::string_view entry_name(const Entry& entry) {
    return entry_name(entry, 0);
}

template <class Entry>
auto entry_value(const Entry& entry, int) -> decltype(std::string_view(entry.value)) {
    return std::string_view(entry.value);
}

template <class Entry>
auto entry_value(const Entry& entry, long) -> decltype(std::string_view(entry.second)) {
    return std::string_view(entry.second);
}

template <class Entry>
std::string_view entry_value(const Entry& entry) {
    return entry_value(entry, 0);
}

}  // namespace detail

inline bool TraceParent::valid() const noexcept {
    if (span_id == 0) {
        return false;
    }
    for (const std::uint8_t byte : trace_id) {
        if (byte != 0) {
            return true;
        }
    }
    return false;
}

// Only the characters a value may carry are checked, not what they mean: the keys belong to
// their vendors, and this framework would be guessing at every one of them.
inline bool tracestate_acceptable(std::string_view value) noexcept {
    if (value.empty() || value.size() > TRACESTATE_MAX_SIZE) {
        return false;
    }
    for (const char character : value) {
        if (character == '\r' || character == '\n' || character == '\0') {
            return false;
        }
        if (static_cast<unsigned char>(character) < 0x20U) {
            return false;
        }
    }
    return true;
}

// `traceparent` to ids. Every refusal in the specification is a nullopt here: a version of
// `ff`, a width that is not 55, an id of all zeros, an uppercase digit, a separator that is
// not where it belongs, and a version 0 value that carries anything after the flags. A later
// version is accepted on its first four fields, which is what the specification asks of a
// receiver that does not know the rest.
inline std::optional<TraceParent> parse_traceparent(std::string_view value) noexcept {
    if (value.size() < TRACEPARENT_SIZE) {
        return std::nullopt;
    }
    if (!detail::is_lower_hex(value[0]) || !detail::is_lower_hex(value[1])) {
        return std::nullopt;
    }
    const std::uint8_t version = static_cast<std::uint8_t>((detail::hex_nibble(value[0]) << 4) |
                                                           detail::hex_nibble(value[1]));
    if (version == 0xFFU) {
        return std::nullopt;
    }
    if (value[2] != '-' || value[35] != '-' || value[52] != '-') {
        return std::nullopt;
    }
    if (value.size() != TRACEPARENT_SIZE) {
        // A version this framework does not know may append fields, but it has to keep the
        // separator in front of them; version 0 has no room for anything at all.
        if (version == 0 || value.size() < TRACEPARENT_SIZE + 2 || value[TRACEPARENT_SIZE] != '-') {
            return std::nullopt;
        }
    }

    TraceParent parent;
    if (!detail::decode_hex(value.substr(3, 32), parent.trace_id.data(), parent.trace_id.size())) {
        return std::nullopt;
    }
    std::uint8_t span_bytes[8];
    if (!detail::decode_hex(value.substr(36, 16), span_bytes, sizeof(span_bytes))) {
        return std::nullopt;
    }
    std::uint8_t flags = 0;
    if (!detail::decode_hex(value.substr(53, 2), &flags, 1)) {
        return std::nullopt;
    }
    for (const std::uint8_t byte : span_bytes) {
        parent.span_id = (parent.span_id << 8) | byte;
    }
    // Bit 0 is the sampled flag; every other bit is reserved and is left alone here, because
    // a receiver that reads a flag it does not know is reading a version it does not know.
    parent.sampled = (flags & 0x01U) != 0;
    if (!parent.valid()) {
        return std::nullopt;
    }
    return parent;
}

inline std::string format_traceparent(const TraceParent& parent) {
    std::string out;
    out.reserve(TRACEPARENT_SIZE);
    out += "00-";
    detail::append_hex(out, parent.trace_id.data(), parent.trace_id.size());
    out += '-';
    std::uint8_t span_bytes[8];
    for (std::size_t index = 0; index < sizeof(span_bytes); ++index) {
        span_bytes[index] =
            static_cast<std::uint8_t>((parent.span_id >> (8 * (7 - index))) & 0xFFU);
    }
    detail::append_hex(out, span_bytes, sizeof(span_bytes));
    out += '-';
    out += parent.sampled ? "01" : "00";
    return out;
}

// Writes the pair onto a header list, whatever that list holds: `std::pair` for HTTP/1 and
// `http2::HeaderField` for HTTP/2 both take a braced two string value. False when the parent
// carries no ids, because the alternative is an unreadable header on the wire.
template <class List>
bool inject_traceparent(List& headers, const TraceParent& parent) {
    if (!parent.valid()) {
        return false;
    }
    headers.push_back(
        typename List::value_type{std::string(TRACEPARENT_HEADER), format_traceparent(parent)});
    if (tracestate_acceptable(parent.tracestate)) {
        headers.push_back(
            typename List::value_type{std::string(TRACESTATE_HEADER), parent.tracestate});
    }
    return true;
}

// The ids a peer sent, or nothing. A duplicate `traceparent` and a duplicate `tracestate` are
// both a malformed context -- a proxy that appends instead of replacing produces them -- so
// the trace is treated as absent rather than joined on a guess.
template <class List>
std::optional<TraceParent> extract_traceparent(const List& headers) {
    std::string_view raw;
    std::string_view state;
    bool seen_raw = false;
    bool seen_state = false;
    for (const auto& entry : headers) {
        const std::string_view name = detail::entry_name(entry);
        if (detail::equals_ignore_case(name, TRACEPARENT_HEADER)) {
            if (seen_raw) {
                return std::nullopt;
            }
            seen_raw = true;
            raw = detail::entry_value(entry);
        } else if (detail::equals_ignore_case(name, TRACESTATE_HEADER)) {
            if (seen_state) {
                return std::nullopt;
            }
            seen_state = true;
            state = detail::entry_value(entry);
        }
    }
    if (!seen_raw) {
        return std::nullopt;
    }
    std::optional<TraceParent> parent = parse_traceparent(raw);
    if (!parent) {
        return std::nullopt;
    }
    if (seen_state && tracestate_acceptable(state)) {
        parent->tracestate = std::string(state);
    }
    return parent;
}

}  // namespace tinyrpc::trace

#endif  // TINYRPC_TRACE_W3C_HPP
