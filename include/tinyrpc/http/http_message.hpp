#ifndef TINYRPC_HTTP_HTTP_MESSAGE_HPP
#define TINYRPC_HTTP_HTTP_MESSAGE_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::http {

// The method is the token on the wire, kept verbatim: RFC 9110 section 9.1
// method names are case-sensitive and an endpoint may define its own. The nine
// standard methods are constants; `known()` only answers whether the token is
// one of them, which is what separates a 405 from a 501.
struct HttpMethod {
    std::string_view token;

    constexpr HttpMethod() noexcept = default;
    constexpr HttpMethod(std::string_view value) noexcept : token(value) {}

    // Declared here, defined below the class: a static data member cannot be
    // defined with its own yet-incomplete type.
    static const HttpMethod GET;
    static const HttpMethod HEAD;
    static const HttpMethod POST;
    static const HttpMethod PUT;
    static const HttpMethod PATCH;
    // Windows headers define `DELETE` as an access-rights constant, so the member
    // carries the three-letter spelling while the wire token stays `DELETE`.
    static const HttpMethod DEL;
    static const HttpMethod OPTIONS;
    static const HttpMethod TRACE;
    static const HttpMethod CONNECT;

    constexpr bool empty() const noexcept { return token.empty(); }

    constexpr bool known() const noexcept {
        return token == "GET" || token == "HEAD" || token == "POST" || token == "PUT" ||
               token == "PATCH" || token == "DELETE" || token == "OPTIONS" || token == "TRACE" ||
               token == "CONNECT";
    }
};

constexpr bool operator==(HttpMethod left, HttpMethod right) noexcept {
    return left.token == right.token;
}

constexpr bool operator!=(HttpMethod left, HttpMethod right) noexcept {
    return !(left == right);
}

inline constexpr HttpMethod HttpMethod::GET{"GET"};
inline constexpr HttpMethod HttpMethod::HEAD{"HEAD"};
inline constexpr HttpMethod HttpMethod::POST{"POST"};
inline constexpr HttpMethod HttpMethod::PUT{"PUT"};
inline constexpr HttpMethod HttpMethod::PATCH{"PATCH"};
inline constexpr HttpMethod HttpMethod::DEL{"DELETE"};
inline constexpr HttpMethod HttpMethod::OPTIONS{"OPTIONS"};
inline constexpr HttpMethod HttpMethod::TRACE{"TRACE"};
inline constexpr HttpMethod HttpMethod::CONNECT{"CONNECT"};

// The bounds a peer is allowed to push against. The defaults are the compile time
// constants, so an existing caller keeps today's behaviour; a deployment that wants a
// different trade-off between memory and message size passes its own set.
// A field name is a token: letters, digits and the handful of punctuation marks the
// grammar reserves. Anything else -- a space, a separator, an obs-text byte -- is how a
// header line tries to be two headers to one parser and one to another.
inline bool is_http_token_char(char character) {
    const auto byte = static_cast<unsigned char>(character);
    if (byte >= 0x80) {
        return false;
    }
    constexpr std::string_view TOKEN_SPECIALS = "!#$%&'*+-.^_`|~";
    return (byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'z') ||
           (byte >= 'A' && byte <= 'Z') || TOKEN_SPECIALS.find(character) != std::string_view::npos;
}

inline bool is_http_token(std::string_view text) {
    if (text.empty()) {
        return false;
    }
    for (const char character : text) {
        if (!is_http_token_char(character)) {
            return false;
        }
    }
    return true;
}

// A field value carries visible bytes, space, horizontal tab and obs-text. A control
// byte other than tab is not a value: it is either a truncation or an injection.
inline bool is_http_field_value(std::string_view text) {
    for (const char character : text) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte == '\t') {
            continue;
        }
        if (byte < 0x20 || byte == 0x7f) {
            return false;
        }
    }
    return true;
}

// The four shapes a request target takes, as RFC 9112 section 3.2 names them. The
// `_FORM` suffix keeps these enumerators away from the `ABSOLUTE` macro that
// `<wingdi.h>` defines, which would rewrite the name before the compiler saw it.
enum class HttpTargetForm {
    ORIGIN_FORM,     // `/path?query`
    ABSOLUTE_FORM,   // `http://host[:port]/path?query`
    AUTHORITY_FORM,  // `host:port`, for CONNECT
    ASTERISK_FORM,   // `*`, for OPTIONS
};

struct HttpLimits {
    std::size_t max_request_line_length = HTTP_MAX_REQUEST_LINE_LENGTH;
    std::size_t max_header_size = HTTP_MAX_HEADER_SIZE;
    std::size_t max_header_count = HTTP_MAX_HEADER_COUNT;
    std::size_t max_body_size = HTTP_MAX_BODY_SIZE;
    // Bytes this connection may buffer while a request is still incomplete.
    std::size_t max_pending_input_size = HTTP_MAX_PENDING_INPUT_SIZE;
    // Requests the server answers back to back before a pipelined burst is refused.
    std::size_t max_pipelined_requests = HTTP_MAX_PIPELINED_REQUESTS;
};

struct HttpRequest {
    HttpMethod method = HttpMethod::GET;
    std::string target;
    // Which form the target took, and the pieces recovered from it. `authority` is set
    // only for absolute-form and authority-form; `path` is `*` for asterisk-form.
    HttpTargetForm target_form = HttpTargetForm::ORIGIN_FORM;
    std::string authority;
    std::string path;
    std::string query;
    int minor_version = 0;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    // Bytes consumed by this request, including the blank line and body.
    std::size_t encoded_size = 0;

    const std::string* header(std::string_view name) const {
        for (const auto& [fst, snd] : headers) {
            if (equals_ignore_case(fst, name)) {
                return &snd;
            }
        }
        return nullptr;
    }

    bool keep_alive() const {
        const std::string* connection = header("connection");
        if (connection != nullptr) {
            if (equals_ignore_case(*connection, "close")) {
                return false;
            }
            if (equals_ignore_case(*connection, "keep-alive")) {
                return true;
            }
        }
        return minor_version >= 1;
    }

    static bool equals_ignore_case(std::string_view left, std::string_view right) {
        if (left.size() != right.size()) {
            return false;
        }
        for (std::size_t index = 0; index < left.size(); ++index) {
            const auto a = static_cast<unsigned char>(left[index]);
            const auto b = static_cast<unsigned char>(right[index]);
            const auto lower_a = (a >= 'A' && a <= 'Z') ? static_cast<unsigned char>(a + 32) : a;
            const auto lower_b = (b >= 'A' && b <= 'Z') ? static_cast<unsigned char>(b + 32) : b;
            if (lower_a != lower_b) {
                return false;
            }
        }
        return true;
    }
};

// A status code with the reason phrase that goes with it: one name carries both, so a call
// site reads `codes::NO_CONTENT` instead of spelling 204, and the status line, the bodyless
// rules and the default error body cannot drift apart.
struct HttpStatus {
    int code;
    std::string_view phrase;

    // The code is the identity of a status; the phrase is the text that belongs to it.
    friend constexpr bool operator==(const HttpStatus& lhs, const HttpStatus& rhs) noexcept {
        return lhs.code == rhs.code;
    }
    friend constexpr bool operator!=(const HttpStatus& lhs, const HttpStatus& rhs) noexcept {
        return lhs.code != rhs.code;
    }
};

// The statuses this server answers with, plus the ones a handler is likely to return. They
// live in namespace scope rather than as `static constexpr` members: a member of a class
// would need that class to be complete inside its own definition.
namespace codes {

inline constexpr HttpStatus CONTINUE{100, "Continue"};
inline constexpr HttpStatus SWITCHING_PROTOCOLS{101, "Switching Protocols"};
inline constexpr HttpStatus OK{200, "OK"};
inline constexpr HttpStatus CREATED{201, "Created"};
inline constexpr HttpStatus ACCEPTED{202, "Accepted"};
inline constexpr HttpStatus NON_AUTHORITATIVE_INFORMATION{203, "Non-Authoritative Information"};
inline constexpr HttpStatus NO_CONTENT{204, "No Content"};
inline constexpr HttpStatus RESET_CONTENT{205, "Reset Content"};
inline constexpr HttpStatus PARTIAL_CONTENT{206, "Partial Content"};
inline constexpr HttpStatus MULTIPLE_CHOICES{300, "Multiple Choices"};
inline constexpr HttpStatus MOVED_PERMANENTLY{301, "Moved Permanently"};
inline constexpr HttpStatus FOUND{302, "Found"};
inline constexpr HttpStatus SEE_OTHER{303, "See Other"};
inline constexpr HttpStatus NOT_MODIFIED{304, "Not Modified"};
inline constexpr HttpStatus TEMPORARY_REDIRECT{307, "Temporary Redirect"};
inline constexpr HttpStatus PERMANENT_REDIRECT{308, "Permanent Redirect"};
inline constexpr HttpStatus BAD_REQUEST{400, "Bad Request"};
inline constexpr HttpStatus UNAUTHORIZED{401, "Unauthorized"};
inline constexpr HttpStatus FORBIDDEN{403, "Forbidden"};
inline constexpr HttpStatus NOT_FOUND{404, "Not Found"};
inline constexpr HttpStatus METHOD_NOT_ALLOWED{405, "Method Not Allowed"};
inline constexpr HttpStatus REQUEST_TIMEOUT{408, "Request Timeout"};
inline constexpr HttpStatus CONFLICT{409, "Conflict"};
inline constexpr HttpStatus GONE{410, "Gone"};
inline constexpr HttpStatus LENGTH_REQUIRED{411, "Length Required"};
inline constexpr HttpStatus PAYLOAD_TOO_LARGE{413, "Payload Too Large"};
inline constexpr HttpStatus URI_TOO_LONG{414, "URI Too Long"};
inline constexpr HttpStatus UNSUPPORTED_MEDIA_TYPE{415, "Unsupported Media Type"};
inline constexpr HttpStatus UPGRADE_REQUIRED{426, "Upgrade Required"};
inline constexpr HttpStatus PRECONDITION_REQUIRED{428, "Precondition Required"};
inline constexpr HttpStatus TOO_MANY_REQUESTS{429, "Too Many Requests"};
inline constexpr HttpStatus REQUEST_HEADER_FIELDS_TOO_LARGE{431, "Request Header Fields Too Large"};
inline constexpr HttpStatus INTERNAL_SERVER_ERROR{500, "Internal Server Error"};
inline constexpr HttpStatus NOT_IMPLEMENTED{501, "Not Implemented"};
inline constexpr HttpStatus BAD_GATEWAY{502, "Bad Gateway"};
inline constexpr HttpStatus SERVICE_UNAVAILABLE{503, "Service Unavailable"};
inline constexpr HttpStatus GATEWAY_TIMEOUT{504, "Gateway Timeout"};
inline constexpr HttpStatus HTTP_VERSION_NOT_SUPPORTED{505, "HTTP Version Not Supported"};

// Every named status, for the code-to-phrase lookup below. A name added above and forgotten
// here still works as a constant; only `reason_phrase` would not find it.
inline constexpr HttpStatus ALL[] = {
    CONTINUE,
    SWITCHING_PROTOCOLS,
    OK,
    CREATED,
    ACCEPTED,
    NON_AUTHORITATIVE_INFORMATION,
    NO_CONTENT,
    RESET_CONTENT,
    PARTIAL_CONTENT,
    MULTIPLE_CHOICES,
    MOVED_PERMANENTLY,
    FOUND,
    SEE_OTHER,
    NOT_MODIFIED,
    TEMPORARY_REDIRECT,
    PERMANENT_REDIRECT,
    BAD_REQUEST,
    UNAUTHORIZED,
    FORBIDDEN,
    NOT_FOUND,
    METHOD_NOT_ALLOWED,
    REQUEST_TIMEOUT,
    CONFLICT,
    GONE,
    LENGTH_REQUIRED,
    PAYLOAD_TOO_LARGE,
    URI_TOO_LONG,
    UNSUPPORTED_MEDIA_TYPE,
    UPGRADE_REQUIRED,
    PRECONDITION_REQUIRED,
    TOO_MANY_REQUESTS,
    REQUEST_HEADER_FIELDS_TOO_LARGE,
    INTERNAL_SERVER_ERROR,
    NOT_IMPLEMENTED,
    BAD_GATEWAY,
    SERVICE_UNAVAILABLE,
    GATEWAY_TIMEOUT,
    HTTP_VERSION_NOT_SUPPORTED,
};

}  // namespace codes

struct HttpResponse {
    HttpStatus status = codes::OK;
    std::string content_type = "text/plain; charset=utf-8";
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;

    // A 1xx, 204, 205 or 304 answer never carries content, whatever the caller asks for.
    static constexpr bool bodyless(int code) noexcept {
        return (code >= 100 && code < 200) || code == codes::NO_CONTENT.code ||
               code == codes::RESET_CONTENT.code || code == codes::NOT_MODIFIED.code;
    }

    // `minor_version` is the version the peer spoke, so a 1.1 exchange is answered in
    // 1.1 instead of the fixed 1.0 this used to emit. `include_body` is how a HEAD reply
    // describes the body it would have sent without sending it; a bodyless status never
    // carries one, whichever the caller asks for.
    std::string serialize(int minor_version, bool keep_alive, bool include_body = true) const {
        const bool bodyless_status = bodyless(status.code);
        const bool carries_body = include_body && !bodyless_status;
        std::string output;
        output.reserve(128 + body.size());
        output += "HTTP/1.";
        output += std::to_string(minor_version);
        output += ' ';
        output += std::to_string(status.code);
        const std::string_view phrase =
            status.phrase.empty() ? reason_phrase(status.code) : status.phrase;
        if (!phrase.empty()) {
            output += ' ';
            output += phrase;
        }
        output += "\r\n";
        if (!bodyless_status) {
            output += "Content-Type: ";
            output += is_http_field_value(content_type) && !content_type.empty()
                          ? content_type
                          : std::string("text/plain; charset=utf-8");
            output += "\r\n";
        }
        // 204, 304 and 1xx must not name a length at all; 205 is bodyless and has to name
        // zero; a HEAD answer names the length of the body it is not sending.
        if (!bodyless_status || status.code == codes::RESET_CONTENT.code) {
            output += "Content-Length: ";
            output += std::to_string(status.code == codes::RESET_CONTENT.code ? 0 : body.size());
            output += "\r\n";
        }
        output += "Server: tinyrpc\r\nConnection: ";
        output += keep_alive ? "keep-alive" : "close";
        output += "\r\n";
        for (const auto& header : headers) {
            // A name is a token and a value has no control bytes. A field that breaks
            // either rule is dropped rather than escaped, so nothing it carried can be
            // read back as a header of its own.
            if (!is_http_token(header.first) || !is_http_field_value(header.second)) {
                continue;
            }
            output += header.first;
            output += ": ";
            output += header.second;
            output += "\r\n";
        }
        output += "\r\n";
        if (carries_body) {
            output += body;
        }
        return output;
    }

    // A 3xx that names where to go next. The client side decides whether to follow it;
    // this only builds the response a redirect handler returns.
    static HttpResponse redirect(HttpStatus status, std::string location) {
        HttpResponse response;
        response.status = status;
        response.headers.emplace_back("Location", std::move(location));
        response.body.clear();
        return response;
    }

    // The phrase for a bare code, so a handler that writes `HttpStatus{299, ""}` still gets
    // whatever the table knows, and a code the table does not name gets no phrase at all --
    // legal, because the code is what a client reads and the reason is advisory.
    static std::string_view reason_phrase(int status) noexcept {
        for (const HttpStatus& candidate : codes::ALL) {
            if (candidate.code == status) {
                return candidate.phrase;
            }
        }
        return {};
    }
};

// Splits a request target into the four forms above. Returns false when the bytes fit
// none of them; the caller turns that into a malformed request. Which methods may use
// which form is the dispatcher's business, so this only recovers the pieces.
inline bool classify_http_target(std::string_view target, HttpRequest& request) {
    if (target.empty()) {
        return false;
    }
    if (target == "*") {
        request.target_form = HttpTargetForm::ASTERISK_FORM;
        request.path = "*";
        return true;
    }
    if (target[0] == '/') {
        request.target_form = HttpTargetForm::ORIGIN_FORM;
        const std::size_t query_start = target.find('?');
        if (query_start == std::string_view::npos) {
            request.path.assign(target);
        } else {
            request.path.assign(target.substr(0, query_start));
            request.query.assign(target.substr(query_start + 1));
        }
        return true;
    }

    constexpr std::string_view HTTP_SCHEME = "http://";
    constexpr std::string_view HTTPS_SCHEME = "https://";
    std::string_view rest;
    if (target.size() > HTTP_SCHEME.size() && target.substr(0, HTTP_SCHEME.size()) == HTTP_SCHEME) {
        rest = target.substr(HTTP_SCHEME.size());
    } else if (target.size() > HTTPS_SCHEME.size() &&
               target.substr(0, HTTPS_SCHEME.size()) == HTTPS_SCHEME) {
        rest = target.substr(HTTPS_SCHEME.size());
    }
    if (!rest.empty()) {
        // Absolute-form: what a proxy receives, so the authority rides along and an
        // empty path means `/`.
        request.target_form = HttpTargetForm::ABSOLUTE_FORM;
        const std::size_t path_start = rest.find('/');
        if (path_start == std::string_view::npos) {
            request.authority.assign(rest);
            request.path = "/";
        } else {
            request.authority.assign(rest.substr(0, path_start));
            const std::string_view path_and_query = rest.substr(path_start);
            const std::size_t query_start = path_and_query.find('?');
            if (query_start == std::string_view::npos) {
                request.path.assign(path_and_query);
            } else {
                request.path.assign(path_and_query.substr(0, query_start));
                request.query.assign(path_and_query.substr(query_start + 1));
            }
        }
        return !request.authority.empty();
    }

    // Authority-form: `host:port` and nothing else. Without the colon this is a bare
    // word, which is no form at all.
    if (target.find(':') != std::string_view::npos &&
        target.find_first_of("/?") == std::string_view::npos) {
        request.target_form = HttpTargetForm::AUTHORITY_FORM;
        request.authority.assign(target);
        return true;
    }
    return false;
}

inline std::string_view trim(std::string_view text) {
    std::size_t begin = 0;
    while (begin < text.size() && (text[begin] == ' ' || text[begin] == '\t')) {
        ++begin;
    }
    std::size_t end = text.size();
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t')) {
        --end;
    }
    return text.substr(begin, end - begin);
}

// Parses one complete HTTP/1.x request. Returns TRUNCATED when the buffer holds
// only a prefix (caller should read more), and a specific HTTP_* error for a
// malformed or oversized request, which the server turns into a 4xx response.
inline Expected<HttpRequest> parse_http_request(BufferView input,
                                                const HttpLimits& limits = HttpLimits{}) {
    const std::string_view text = input.as_string_view();

    const std::size_t header_end = text.find("\r\n\r\n");
    if (header_end == std::string_view::npos) {
        if (text.size() > limits.max_header_size) {
            return ErrorCode::HTTP_HEADER_TOO_LARGE;
        }
        return ErrorCode::TRUNCATED;
    }
    if (header_end + 4 > limits.max_header_size) {
        return ErrorCode::HTTP_HEADER_TOO_LARGE;
    }

    const std::string_view head = text.substr(0, header_end);
    const std::size_t line_end = head.find("\r\n");
    const std::string_view request_line = head.substr(0, line_end);
    if (request_line.size() > limits.max_request_line_length) {
        return ErrorCode::HTTP_MALFORMED_REQUEST;
    }

    const std::size_t first_space = request_line.find(' ');
    if (first_space == std::string_view::npos) {
        return ErrorCode::HTTP_MALFORMED_REQUEST;
    }
    const std::size_t second_space = request_line.find(' ', first_space + 1);
    if (second_space == std::string_view::npos) {
        return ErrorCode::HTTP_MALFORMED_REQUEST;
    }

    HttpRequest request;
    const std::string_view method = request_line.substr(0, first_space);
    if (method.empty()) {
        return ErrorCode::HTTP_MALFORMED_REQUEST;
    }
    // Carried verbatim: the route table, not this parser, decides whether the
    // method is allowed, so an extension token survives to the dispatcher.
    request.method = HttpMethod(method);

    request.target.assign(request_line.substr(first_space + 1, second_space - first_space - 1));
    if (!classify_http_target(request.target, request)) {
        return ErrorCode::HTTP_MALFORMED_REQUEST;
    }

    const std::string_view version = request_line.substr(second_space + 1);
    if (version.size() != 8 || version.substr(0, 5) != "HTTP/" || version[6] != '.') {
        return ErrorCode::HTTP_MALFORMED_REQUEST;
    }
    if (version[5] != '1' || (version[7] != '0' && version[7] != '1')) {
        return ErrorCode::HTTP_MALFORMED_REQUEST;
    }
    request.minor_version = version[7] == '1' ? 1 : 0;

    std::size_t content_length = 0;
    bool has_content_length = false;
    std::size_t offset = line_end == std::string_view::npos ? head.size() : line_end + 2;
    while (offset < head.size()) {
        const std::size_t next = head.find("\r\n", offset);
        const std::string_view line = head.substr(
            offset, next == std::string_view::npos ? head.size() - offset : next - offset);
        offset = next == std::string_view::npos ? head.size() : next + 2;
        if (line.empty()) {
            continue;
        }
        if (request.headers.size() >= limits.max_header_count) {
            return ErrorCode::HTTP_TOO_MANY_HEADERS;
        }
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos) {
            return ErrorCode::HTTP_MALFORMED_REQUEST;
        }
        // No trimming on the name side: a leading space would otherwise turn
        // `\r\n Foo: 1` into an acceptable header, which is exactly the ambiguity
        // request smuggling lives in.
        const std::string_view name = line.substr(0, colon);
        const std::string_view value = trim(line.substr(colon + 1));
        if (!is_http_token(name) || !is_http_field_value(value)) {
            return ErrorCode::HTTP_MALFORMED_REQUEST;
        }
        if (HttpRequest::equals_ignore_case(name, "transfer-encoding")) {
            // v1 only understands Content-Length bodies.
            return ErrorCode::HTTP_MALFORMED_REQUEST;
        }
        if (HttpRequest::equals_ignore_case(name, "content-length")) {
            if (has_content_length || value.empty()) {
                return ErrorCode::HTTP_MALFORMED_REQUEST;
            }
            std::size_t parsed = 0;
            for (const char character : value) {
                if (character < '0' || character > '9') {
                    return ErrorCode::HTTP_MALFORMED_REQUEST;
                }
                parsed = parsed * 10 + static_cast<std::size_t>(character - '0');
                if (parsed > limits.max_body_size) {
                    return ErrorCode::HTTP_BODY_TOO_LARGE;
                }
            }
            content_length = parsed;
            has_content_length = true;
        }
        request.headers.emplace_back(std::string(name), std::string(value));
    }

    const std::size_t body_start = header_end + 4;
    if (body_start + content_length > text.size()) {
        return ErrorCode::TRUNCATED;
    }
    request.body.assign(text.substr(body_start, content_length));
    request.encoded_size = body_start + content_length;
    return request;
}

}  // namespace tinyrpc::http

#endif  // TINYRPC_HTTP_HTTP_MESSAGE_HPP
