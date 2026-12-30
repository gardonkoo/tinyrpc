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
#include "tinyrpc/http/body.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::http {

// The method is the token on the wire, kept verbatim: RFC 9110 section 9.1
// method names are case-sensitive and an endpoint may define its own. The nine
// standard methods are constants; `known()` only answers whether the token is
// one of them, which is what separates a 405 from a 501.
struct HttpMethod {
    // Owned rather than a view: a parsed request outlives the buffer it came from -- a
    // connection appends to that buffer before the handler runs, and a view would then name
    // bytes that moved. Every method token fits the small-string buffer, so the copy costs no
    // allocation, and an extension token no longer depends on who is holding the read buffer.
    std::string token;

    HttpMethod() noexcept = default;
    HttpMethod(std::string_view value) : token(value) {}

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

    bool empty() const noexcept { return token.empty(); }

    bool known() const noexcept {
        return token == "GET" || token == "HEAD" || token == "POST" || token == "PUT" ||
               token == "PATCH" || token == "DELETE" || token == "OPTIONS" || token == "TRACE" ||
               token == "CONNECT";
    }
};

inline bool operator==(HttpMethod left, HttpMethod right) noexcept {
    return left.token == right.token;
}

inline bool operator!=(HttpMethod left, HttpMethod right) noexcept {
    return !(left == right);
}

inline const HttpMethod HttpMethod::GET{"GET"};
inline const HttpMethod HttpMethod::HEAD{"HEAD"};
inline const HttpMethod HttpMethod::POST{"POST"};
inline const HttpMethod HttpMethod::PUT{"PUT"};
inline const HttpMethod HttpMethod::PATCH{"PATCH"};
inline const HttpMethod HttpMethod::DEL{"DELETE"};
inline const HttpMethod HttpMethod::OPTIONS{"OPTIONS"};
inline const HttpMethod HttpMethod::TRACE{"TRACE"};
inline const HttpMethod HttpMethod::CONNECT{"CONNECT"};

// The bounds a peer is allowed to push against. The defaults are the compile time
// constants, so an existing caller keeps today's behaviour; a deployment that wants a
// different trade-off between memory and message size passes its own set.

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
    // The trailer section of a chunked body, in wire order. Empty for every other framing:
    // a trailer is not a header, so it cannot be answered from `header()` and cannot be
    // mistaken for one.
    HttpTrailerList trailers;
    // Bytes consumed by this request, including the blank line and body.
    std::size_t encoded_size = 0;
    // The address of the peer that sent this request, as the kernel reports it and without a
    // port. The server fills it in before the handler runs; empty means "not known" -- a
    // request a caller built itself, or a socket the kernel would not name -- and never "no
    // peer", so a handler that needs to tell callers apart must treat empty as one shared
    // bucket rather than as its own.
    std::string peer;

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

// One parsed HTTP response handed back to a client caller. It lives beside the request it
// answers rather than beside the client that read it: the response reader and the state
// machine that drives it are two layers, and only one of them may own the type.
struct HttpResponseMessage {
    int status = 0;
    std::string reason_phrase;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    // The trailer section of a chunked body, in the order the peer sent it. Empty for any
    // other framing: there is nowhere to put a field after a body that had no terminator.
    std::vector<std::pair<std::string, std::string>> trailers;

    const std::string* header(std::string_view name) const {
        for (const auto& entry : headers) {
            if (HttpRequest::equals_ignore_case(entry.first, name)) {
                return &entry.second;
            }
        }
        return nullptr;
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
inline constexpr HttpStatus NOT_ACCEPTABLE{406, "Not Acceptable"};
inline constexpr HttpStatus REQUEST_TIMEOUT{408, "Request Timeout"};
inline constexpr HttpStatus CONFLICT{409, "Conflict"};
inline constexpr HttpStatus GONE{410, "Gone"};
inline constexpr HttpStatus LENGTH_REQUIRED{411, "Length Required"};
inline constexpr HttpStatus PAYLOAD_TOO_LARGE{413, "Payload Too Large"};
inline constexpr HttpStatus URI_TOO_LONG{414, "URI Too Long"};
inline constexpr HttpStatus UNSUPPORTED_MEDIA_TYPE{415, "Unsupported Media Type"};
inline constexpr HttpStatus EXPECTATION_FAILED{417, "Expectation Failed"};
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
    NOT_ACCEPTABLE,
    REQUEST_TIMEOUT,
    CONFLICT,
    GONE,
    LENGTH_REQUIRED,
    PAYLOAD_TOO_LARGE,
    URI_TOO_LONG,
    UNSUPPORTED_MEDIA_TYPE,
    EXPECTATION_FAILED,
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

    // True when the bytes in `body` may be run through a content coding if the caller asked
    // for one. Off by default, and deliberately: a handler that already writes packed bytes
    // -- an archive, an image, a frame off the wire -- is exactly the response a compressor
    // makes bigger, and it should not have to opt out of something it never wanted.
    bool compressible = false;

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

// What the head alone decides: every field that needs no body byte, plus the framing
// decision the body seam needs and the two things a server must answer before it reads
// anything else. Split from `parse_http_request` because a server that has to buffer a
// whole message before it can answer one cannot say `100 Continue` in time, and cannot
// take a body larger than its read buffer.
struct HttpHeadOutcome {
    HttpRequest request;
    FramingPolicy policy = FramingPolicy::BODYLESS;
    // The length a `Content-Length` promised; zero for every other framing.
    std::size_t content_length = 0;
    // Bytes of head, the blank line included: where the body would start.
    std::size_t head_bytes = 0;
    // `Expect: 100-continue`, validated: the only expectation this server honours.
    bool expects_continue = false;
    // An `Expect` this server cannot honour, which is a 417 rather than a bad request.
    bool unsupported_expectation = false;
};

// Parses one request head. Returns TRUNCATED while the blank line is missing, and a specific
// HTTP_* error for a head that cannot be honoured -- including the two framings this server
// refuses to guess at: a body that is both chunked and declared, and a transfer coding it
// does not implement.
inline Expected<HttpHeadOutcome> parse_http_request_head(BufferView input,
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

    HttpHeadOutcome outcome;
    HttpRequest& request = outcome.request;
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
    bool has_transfer_encoding = false;
    bool chunked = false;
    bool wants_continue = false;
    bool unsupported_expectation = false;
    bool has_upgrade = false;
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
            if (has_transfer_encoding) {
                // The same coding announced by two headers: parsers that disagree about
                // which one wins are the shape smuggling is built on, so the message is
                // refused instead of merged.
                return ErrorCode::HTTP_MALFORMED_REQUEST;
            }
            has_transfer_encoding = true;
            // A list is legal; this server implements exactly one coding, and only as the
            // last one. A coding it does not know is not a malformed request -- it is a
            // version of the protocol this endpoint does not speak, which is what a 501
            // says, and the server maps this error to it.
            std::size_t cursor = 0;
            for (;;) {
                const std::size_t comma = value.find(',', cursor);
                const std::string_view coding = trim(
                    value.substr(cursor, comma == std::string_view::npos ? value.size() - cursor
                                                                         : comma - cursor));
                if (!HttpRequest::equals_ignore_case(coding, "chunked")) {
                    return ErrorCode::HTTP_PROTOCOL_UNSUPPORTED;
                }
                if (chunked) {
                    // `chunked, chunked`: a second coding that means nothing and proves
                    // nothing about the first.
                    return ErrorCode::HTTP_MALFORMED_REQUEST;
                }
                chunked = true;
                if (comma == std::string_view::npos) {
                    break;
                }
                cursor = comma + 1;
            }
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
        if (HttpRequest::equals_ignore_case(name, "expect")) {
            // The handshake is worth honouring because it saves the client a body it would
            // otherwise upload to be refused. Anything else is answered, not guessed at.
            if (HttpRequest::equals_ignore_case(value, "100-continue")) {
                wants_continue = true;
            } else {
                unsupported_expectation = true;
            }
        }
        if (HttpRequest::equals_ignore_case(name, "upgrade")) {
            has_upgrade = true;
        }
        request.headers.emplace_back(std::string(name), std::string(value));
    }

    if (chunked && has_content_length) {
        // Both framings on one message: whichever this server believes, the next hop may
        // believe the other one. There is no safe reading, so there is no reading.
        return ErrorCode::HTTP_MALFORMED_REQUEST;
    }

    outcome.head_bytes = header_end + 4;
    outcome.content_length = content_length;
    outcome.expects_continue = wants_continue;
    outcome.unsupported_expectation = unsupported_expectation;
    if (chunked) {
        outcome.policy = FramingPolicy::CHUNKED;
    } else if (has_content_length && content_length > 0) {
        outcome.policy = FramingPolicy::CONTENT_LENGTH;
    } else {
        outcome.policy = FramingPolicy::BODYLESS;
    }
    // A CONNECT tunnel or an `Upgrade` request: from the blank line on the bytes are not
    // bodies any more, and only the layer that takes the connection over can read them.
    if (has_upgrade || request.method == HttpMethod::CONNECT) {
        outcome.policy = FramingPolicy::UPGRADE;
    }
    return outcome;
}

// Parses one complete HTTP/1.x request out of bytes that are already in hand. Returns
// TRUNCATED when the buffer holds only a prefix (caller should read more), and a specific
// HTTP_* error for a malformed or oversized request, which the server turns into a 4xx
// response. A server reads a body through the seam instead; this wrapper stays because a
// caller holding the whole message -- a test, or an in-process hop -- is a legitimate one.
inline Expected<HttpRequest> parse_http_request(BufferView input,
                                                const HttpLimits& limits = HttpLimits{}) {
    Expected<HttpHeadOutcome> head = parse_http_request_head(input, limits);
    if (!head.has_value()) {
        return head.error();
    }
    HttpRequest request = std::move(head.value().request);
    const std::string_view text = input.as_string_view();
    const std::size_t body_start = head.value().head_bytes;
    BodyLimits body_limits;
    body_limits.max_body_size = limits.max_body_size;
    switch (head.value().policy) {
        case FramingPolicy::BODYLESS:
            request.encoded_size = body_start;
            return request;
        case FramingPolicy::CONTENT_LENGTH:
            if (body_start + head.value().content_length > text.size()) {
                return ErrorCode::TRUNCATED;
            }
            request.body.assign(text.substr(body_start, head.value().content_length));
            request.encoded_size = body_start + head.value().content_length;
            return request;
        case FramingPolicy::CHUNKED: {
            Buffer source;
            source.append(text.substr(body_start));
            BodyReader reader{FramingPolicy::CHUNKED, 0, body_limits};
            for (;;) {
                const Expected<BodyChunk> chunk = reader.next(source);
                if (!chunk.has_value()) {
                    return chunk.error();
                }
                request.body.append(chunk.value().data.data(), chunk.value().data.size());
                if (chunk.value().end) {
                    break;
                }
            }
            request.trailers = reader.trailers();
            // Whatever the seam left behind belongs to the next message, so it is not this
            // request's bytes.
            request.encoded_size = text.size() - source.size();
            return request;
        }
        case FramingPolicy::UPGRADE:
            // Nothing past the head is a body: it is the first bytes of the next protocol.
            request.encoded_size = body_start;
            return request;
        case FramingPolicy::CLOSE_DELIMITED:
            break;
    }
    // A request never is close-delimited (that framing belongs to responses), but the seam
    // names it, so the buffered reader takes what it was given rather than inventing a
    // length.
    request.body.assign(text.substr(body_start));
    request.encoded_size = text.size();
    return request;
}

}  // namespace tinyrpc::http

#endif  // TINYRPC_HTTP_HTTP_MESSAGE_HPP
