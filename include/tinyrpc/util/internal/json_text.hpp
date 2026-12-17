#ifndef TINYRPC_UTIL_JSON_TEXT_HPP
#define TINYRPC_UTIL_JSON_TEXT_HPP

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace tinyrpc::util::internal::json_text {

// Appends `text` with the escapes JSON requires, and nothing else.
//
// The encoders that need this — the OTLP trace exporter and the OTLP metric exporter — both
// build their bodies by hand rather than through a DOM, so this is the one place where a
// string from the application (a service name, a label value, a method name) meets the wire
// format. Control bytes below 0x20 are the only ones that cannot appear literally, and they
// are escaped numerically, which keeps the output valid regardless of what the caller passed.
inline void append_escaped(std::string& out, std::string_view text) {
    char escape[8];
    for (const char raw : text) {
        const auto byte = static_cast<unsigned char>(raw);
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
                if (byte < 0x20) {
                    std::snprintf(escape, sizeof(escape), "\\u%04x", byte);
                    out += escape;
                } else {
                    out += raw;
                }
                break;
        }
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