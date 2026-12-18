#ifndef TINYRPC_HTTP2_HEADERS_HPP
#define TINYRPC_HTTP2_HEADERS_HPP

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/internal/hpack.hpp"

namespace tinyrpc::http2::internal {

// The rules a request's header list has to follow, RFC 9113 section 8.1 and 8.2.
//
// The decoder above turns bytes into a field list; this header decides whether that list
// describes a request at all. The split matters: a list that is merely unusual is still a
// request, while one that repeats `:path`, puts `:method` after a regular field, or carries
// `connection` describes something the peer is confused about -- and a server that guesses
// what it meant is exactly the gap request smuggling lives in.
//
// Everything here is a pure function over a decoded list, so the rules are tested one at a
// time instead of through a socket.

struct RequestHead {
    std::string method;
    std::string path;
    std::string scheme;
    std::string authority;
    std::string content_type;
    // What gRPC calls metadata: every regular field, in the order it arrived. `te: trailers`
    // is left out because it describes the transport, not the call.
    std::vector<std::pair<std::string, std::string>> metadata;
};

constexpr bool is_pseudo_header(std::string_view name) noexcept {
    return !name.empty() && name.front() == ':';
}

// RFC 9110 tchar, minus the uppercase letters RFC 9113 forbids in a field name.
constexpr bool is_field_name_byte(char character) noexcept {
    const auto byte = static_cast<unsigned char>(character);
    if (byte <= 0x20U || byte >= 0x7FU) {
        return false;
    }
    if (byte >= 'A' && byte <= 'Z') {
        return false;
    }
    switch (character) {
        case ')':
        case '(':
        case ',':
        case '/':
        case ':':
        case ';':
        case '<':
        case '=':
        case '>':
        case '?':
        case '@':
        case '[':
        case '\\':
        case ']':
        case '{':
        case '}':
        case '"':
            return false;
        default:
            return true;
    }
}

inline bool is_valid_field_name(std::string_view name) noexcept {
    if (name.empty()) {
        return false;
    }
    for (const char character : name) {
        if (!is_field_name_byte(character)) {
            return false;
        }
    }
    return true;
}

// RFC 9113 section 8.2.1: a field value must not contain NUL, LF or CR, and must not
// start or end with a space or tab -- a peer strips those, so a value that relies on
// them is not the value that would arrive.
inline bool is_valid_field_value(std::string_view value) noexcept {
    if (!value.empty()) {
        const bool leading = value.front() == ' ' || value.front() == '\t';
        const bool trailing = value.back() == ' ' || value.back() == '\t';
        if (leading || trailing) {
            return false;
        }
    }
    for (const char character : value) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte == 0x00U || byte == '\n' || byte == '\r') {
            return false;
        }
    }
    return true;
}

// The fields a connection owns rather than a request: RFC 9113 section 8.2.2 says a request
// that carries one is malformed. `te` is the one that survives, and only as `trailers`.
constexpr bool is_connection_specific(std::string_view name) noexcept {
    return name == "connection" || name == "keep-alive" || name == "proxy-connection" ||
           name == "transfer-encoding" || name == "upgrade";
}

// One length field that disagrees with another is how two hops end up framing different
// bodies; the protocol asks for a single value and this refuses the rest.
inline Expected<void> check_content_length(
    const std::vector<std::pair<std::string, std::string>>& fields) {
    const std::string* seen = nullptr;
    for (const auto& [name, value] : fields) {
        if (name != "content-length") {
            continue;
        }
        if (value.empty()) {
            return ErrorCode::HTTP2_PROTOCOL_ERROR;
        }
        for (const char character : value) {
            if (character < '0' || character > '9') {
                return ErrorCode::HTTP2_PROTOCOL_ERROR;
            }
        }
        if (seen != nullptr && *seen != value) {
            return ErrorCode::HTTP2_PROTOCOL_ERROR;
        }
        seen = &value;
    }
    return make_ok();
}

// The header list of a request, or why it is not one. Every refusal is a connection error
// on this side: the stream is not answered with a status, because the peer is not speaking
// HTTP/2 correctly and answering would tell it the request was understood.
inline Expected<RequestHead> parse_request_head(const std::vector<HeaderField>& fields) {
    if (fields.empty() || fields.size() > HTTP2_MAX_HEADER_COUNT) {
        return ErrorCode::HTTP2_PROTOCOL_ERROR;
    }
    RequestHead head;
    std::vector<std::pair<std::string, std::string>> regular;
    regular.reserve(fields.size());
    bool regular_seen = false;
    bool has_method = false;
    bool has_path = false;
    bool has_scheme = false;
    bool has_authority = false;
    for (const HeaderField& field : fields) {
        // A pseudo header's `:` is the name's first byte, not part of the name: validating the
        // whole string would reject `:method` and every real request with it.
        const std::string_view bare = is_pseudo_header(field.name)
                                          ? std::string_view(field.name).substr(1)
                                          : std::string_view(field.name);
        if (!is_valid_field_name(bare)) {
            return ErrorCode::HTTP2_PROTOCOL_ERROR;
        }
        if (is_pseudo_header(field.name)) {
            if (regular_seen) {
                // A pseudo-header after a regular one: the order is part of the format, and a
                // peer that gets it wrong is not describing a request this server can read.
                return ErrorCode::HTTP2_PROTOCOL_ERROR;
            }
            if (field.name == ":method") {
                if (has_method) {
                    return ErrorCode::HTTP2_PROTOCOL_ERROR;
                }
                has_method = true;
                head.method = field.value;
            } else if (field.name == ":path") {
                if (has_path) {
                    return ErrorCode::HTTP2_PROTOCOL_ERROR;
                }
                has_path = true;
                head.path = field.value;
            } else if (field.name == ":scheme") {
                if (has_scheme) {
                    return ErrorCode::HTTP2_PROTOCOL_ERROR;
                }
                has_scheme = true;
                head.scheme = field.value;
            } else if (field.name == ":authority") {
                if (has_authority) {
                    return ErrorCode::HTTP2_PROTOCOL_ERROR;
                }
                has_authority = true;
                head.authority = field.value;
            } else {
                // `:status` and anything else belongs to a response or does not exist.
                return ErrorCode::HTTP2_PROTOCOL_ERROR;
            }
            continue;
        }
        regular_seen = true;
        if (is_connection_specific(field.name)) {
            return ErrorCode::HTTP2_PROTOCOL_ERROR;
        }
        if (field.name == "te") {
            if (field.value != "trailers") {
                return ErrorCode::HTTP2_PROTOCOL_ERROR;
            }
            continue;
        }
        if (field.name == "content-type") {
            head.content_type = field.value;
        }
        regular.emplace_back(field.name, field.value);
    }
    // The three fields every request needs, and the one shape `:path` may have.
    if (!has_method || !has_path || !has_scheme || head.method.empty()) {
        return ErrorCode::HTTP2_PROTOCOL_ERROR;
    }
    const bool asterisk = head.path == "*" && head.method == "OPTIONS";
    if (head.path.empty() || (!asterisk && head.path.front() != '/')) {
        return ErrorCode::HTTP2_PROTOCOL_ERROR;
    }
    const auto lengths = check_content_length(regular);
    if (!lengths.has_value()) {
        return lengths.error();
    }
    head.metadata = std::move(regular);
    return head;
}

}  // namespace tinyrpc::http2::internal

#endif  // TINYRPC_HTTP2_HEADERS_HPP