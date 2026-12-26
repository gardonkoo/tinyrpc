#ifndef TINYRPC_UTIL_JSON_TEXT_HPP
#define TINYRPC_UTIL_JSON_TEXT_HPP

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

#include "tinyrpc/util/internal/utf8.hpp"

namespace tinyrpc::util::internal::json_text {

// Appends `text` so that it can sit between quotes in a JSON document.
//
// The encoders that need this — the OTLP trace exporter, the OTLP metric exporter and the admin
// server's own replies — build their bodies by hand rather than through a DOM, so this is the
// one place where a string from the application (a service name, a label value, a method name,
// a configuration value read back) meets the wire format. Two kinds of byte cannot appear
// literally, and both are handled here rather than by each caller:
//
// - A byte below 0x20 has a short form for the five that occur in practice and a numeric one
//   (`\u00XX`) for the rest, `\b` and `\f` included. Passing one through — which the admin
//   server used to do — produces a document no parser will read.
// - A byte that is not part of a well formed UTF-8 sequence becomes U+FFFD. Replacing instead of
//   rejecting keeps the rest of the answer readable, which is what a diagnostic surface needs: a
//   peer identity or a label value that arrived corrupt is worth seeing, and the marker says
//   which byte was. A valid sequence is copied whole, never byte by byte.
inline void append_escaped(std::string& out, std::string_view text) {
    char escape[8];
    std::size_t index = 0;
    while (index < text.size()) {
        const char raw = text[index];
        const auto byte = static_cast<unsigned char>(raw);
        if (byte < 0x20U || raw == '"' || raw == '\\') {
            switch (raw) {
                case '"':
                    out += "\\\"";
                    break;
                case '\\':
                    out += "\\\\";
                    break;
                case '\n':
                    out += "\\n";
                    break;
                case '\r':
                    out += "\\r";
                    break;
                case '\t':
                    out += "\\t";
                    break;
                default:
                    std::snprintf(escape, sizeof(escape), "\\u%04x", byte);
                    out += escape;
                    break;
            }
            ++index;
            continue;
        }
        const std::size_t length = utf8::sequence_length(text, index);
        if (length == 0) {
            out += "\\ufffd";
            ++index;
            continue;
        }
        out.append(text.data() + index, length);
        index += length;
    }
}

// Appends `value` as a quoted string.
inline void append_quoted(std::string& out, std::string_view text) {
    out += '"';
    append_escaped(out, text);
    out += '"';
}

// OTLP/JSON wants int64 fields as strings, because a JSON number is a double in most parsers
// and an epoch nanosecond timestamp, a bucket count or a histogram sum does not survive that.
inline void append_uint64_as_string(std::string& out, std::uint64_t value) {
    char formatted[24];
    std::snprintf(formatted, sizeof(formatted), "\"%llu\"", static_cast<unsigned long long>(value));
    out += formatted;
}

}  // namespace tinyrpc::util::internal::json_text

#endif  // TINYRPC_UTIL_JSON_TEXT_HPP