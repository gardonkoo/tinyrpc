#ifndef TINYRPC_HTTP_INTERNAL_RESPONSE_READER_HPP
#define TINYRPC_HTTP_INTERNAL_RESPONSE_READER_HPP

// One HTTP/1.x response, parsed in whatever slices the socket hands over.
//
// The blocking client read its answer in three nested loops, each of which sat on a socket
// until the bytes it needed arrived. Driven from an event loop there is no one to sit on:
// the loop appends bytes and calls `advance()`, and `advance()` says either "that is the
// whole answer" or "give me more". Every read is therefore a step, not a wait.
//
// Splitting it this way has a second use: the reader owns no socket, so a test can feed it
// the same response one byte at a time, in odd slices, and in fragments that split a CRLF,
// and compare. The state machine is the thing worth testing, and now it can be tested alone.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::http::internal {

// Whether the peer's `Connection` header keeps the socket open, applying the two protocol
// defaults: HTTP/1.1 reuses unless told to close, HTTP/1.0 closes unless told to keep alive.
// The version arrives as the one bit this rule needs and not as the text it was read from:
// that text is a view into the read buffer, and a body larger than the buffer is read in
// several appends, each of which frees the bytes behind the view.
inline bool connection_allows_reuse(
    bool http_1_0, const std::vector<std::pair<std::string, std::string>>& headers) {
    bool saw_keep_alive = false;
    for (const auto& entry : headers) {
        if (!HttpRequest::equals_ignore_case(entry.first, "connection")) {
            continue;
        }
        std::size_t cursor = 0;
        while (cursor < entry.second.size()) {
            const std::size_t comma = entry.second.find(',', cursor);
            const std::size_t end = comma == std::string::npos ? entry.second.size() : comma;
            // Trim a view of the header value, not of a temporary `substr`: a `std::string`
            // temporary would die at the end of this statement and the token would point into
            // freed stack.
            const std::string_view token =
                trim(std::string_view(entry.second).substr(cursor, end - cursor));
            if (HttpRequest::equals_ignore_case(token, "close")) {
                return false;
            }
            if (HttpRequest::equals_ignore_case(token, "keep-alive")) {
                saw_keep_alive = true;
            }
            if (comma == std::string::npos) {
                break;
            }
            cursor = comma + 1;
        }
    }
    if (http_1_0) {
        return saw_keep_alive;
    }
    return true;
}

class ResponseReader {
public:
    enum class Step {
        // The bytes so far are not the whole answer; append more and call again.
        NeedBytes,
        // The answer is complete: `response()` holds it.
        Done,
    };

    // HttpLimits is a handful of sizes and copies for nothing; HttpMethod owns its token, so the
    // move is the one the checker is asking for.
    ResponseReader(HttpLimits limits, HttpMethod method)
        : limits_(limits), method_(std::move(method)) {}

    ResponseReader(const ResponseReader&) = delete;
    ResponseReader& operator=(const ResponseReader&) = delete;

    // The buffer the caller appends the socket's bytes to.
    Buffer& incoming() noexcept { return incoming_; }

    // The peer's end arrived. Bytes still buffered are still the peer's; a body framed by the
    // close ends here, and one framed by a length that arrived short is an error.
    void note_peer_closed() noexcept { peer_closed_ = true; }

    Expected<Step> advance() {
        for (;;) {
            switch (stage_) {
                case Stage::Head: {
                    const std::string_view text = incoming_.as_string_view();
                    const std::size_t header_end = text.find("\r\n\r\n");
                    if (header_end == std::string_view::npos) {
                        if (incoming_.size() > limits_.max_header_size) {
                            return ErrorCode::HTTP_HEADER_TOO_LARGE;
                        }
                        if (peer_closed_) {
                            return ErrorCode::HTTP_PARTIAL_RESPONSE;
                        }
                        return Step::NeedBytes;
                    }
                    // The peek above only bounds a head that has not finished arriving; one
                    // that did arrive whole still has to fit, or the limit would be advisory.
                    if (header_end + 4 > limits_.max_header_size) {
                        return ErrorCode::HTTP_HEADER_TOO_LARGE;
                    }
                    const Expected<bool> interim =
                        parse_head(text.substr(0, header_end), header_end);
                    if (!interim.has_value()) {
                        return interim.error();
                    }
                    if (interim.value()) {
                        // A peer that kept answering "not yet" has not answered. Bounded so
                        // the wait ends instead of following the peer forever.
                        ++interim_seen_;
                        if (interim_seen_ >= HTTP_MAX_INTERIM_RESPONSES) {
                            return ErrorCode::HTTP_MALFORMED_RESPONSE;
                        }
                    }
                    continue;
                }

                // Neither bodyless nor length-delimited: RFC 9112 reads such a body until the
                // peer closes. That is the HTTP/1.0 shape and the shape of anything written
                // by hand, and refusing it dropped bytes the peer did send.
                case Stage::UntilClose: {
                    if (incoming_.size() - body_start_ > limits_.max_body_size) {
                        return ErrorCode::HTTP_BODY_TOO_LARGE;
                    }
                    if (!peer_closed_) {
                        return Step::NeedBytes;
                    }
                    response_.body.assign(incoming_.as_string_view().substr(body_start_));
                    incoming_.clear();
                    // The body ended where the peer closed, so there is no socket left to
                    // reuse whatever the head said about keeping it.
                    framed_ = false;
                    stage_ = Stage::Finished;
                    return Step::Done;
                }

                case Stage::Length: {
                    if (incoming_.size() - body_start_ < content_length_) {
                        if (peer_closed_) {
                            return ErrorCode::HTTP_PARTIAL_RESPONSE;
                        }
                        return Step::NeedBytes;
                    }
                    response_.body.assign(
                        incoming_.as_string_view().substr(body_start_, content_length_));
                    incoming_.consume(body_start_ + content_length_);
                    stage_ = Stage::Finished;
                    return Step::Done;
                }

                case Stage::ChunkSize: {
                    const std::string_view text = incoming_.as_string_view();
                    const std::size_t end = text.find("\r\n", cursor_);
                    if (end == std::string_view::npos) {
                        if (incoming_.size() - cursor_ > limits_.max_header_size) {
                            return ErrorCode::HTTP_MALFORMED_RESPONSE;
                        }
                        if (peer_closed_) {
                            return ErrorCode::HTTP_PARTIAL_RESPONSE;
                        }
                        return Step::NeedBytes;
                    }
                    const Expected<std::size_t> size =
                        parse_chunk_size(text.substr(cursor_, end - cursor_));
                    if (!size.has_value()) {
                        return size.error();
                    }
                    cursor_ = end + 2;
                    if (size.value() == 0) {
                        stage_ = Stage::Trailers;
                        continue;
                    }
                    if (body_.size() + size.value() > HTTP_MAX_RESPONSE_SIZE) {
                        return ErrorCode::HTTP_BODY_TOO_LARGE;
                    }
                    chunk_size_ = size.value();
                    stage_ = Stage::ChunkData;
                    continue;
                }

                case Stage::ChunkData: {
                    // The chunk and the CRLF that terminates it.
                    const std::size_t need = cursor_ + chunk_size_ + 2;
                    if (incoming_.size() < need) {
                        if (peer_closed_) {
                            return ErrorCode::HTTP_PARTIAL_RESPONSE;
                        }
                        return Step::NeedBytes;
                    }
                    const std::string_view text = incoming_.as_string_view();
                    if (text.substr(cursor_ + chunk_size_, 2) != "\r\n") {
                        return ErrorCode::HTTP_MALFORMED_RESPONSE;
                    }
                    body_.append(text.substr(cursor_, chunk_size_));
                    cursor_ = need;
                    stage_ = Stage::ChunkSize;
                    continue;
                }

                // Trailers are collected rather than dropped: they are not part of the body,
                // but they are part of the answer, and leaving them in the buffer would
                // corrupt the next response on a reused socket.
                case Stage::Trailers: {
                    const std::string_view text = incoming_.as_string_view();
                    const std::size_t end = text.find("\r\n", cursor_);
                    if (end == std::string_view::npos) {
                        if (incoming_.size() - cursor_ > limits_.max_header_size) {
                            return ErrorCode::HTTP_MALFORMED_RESPONSE;
                        }
                        if (peer_closed_) {
                            return ErrorCode::HTTP_PARTIAL_RESPONSE;
                        }
                        return Step::NeedBytes;
                    }
                    const std::string_view line = text.substr(cursor_, end - cursor_);
                    const Expected<void> added = parse_trailer(line);
                    if (!added.has_value()) {
                        return added.error();
                    }
                    cursor_ = end + 2;
                    if (line.empty()) {
                        response_.body = std::move(body_);
                        incoming_.consume(cursor_);
                        stage_ = Stage::Finished;
                        return Step::Done;
                    }
                    continue;
                }

                case Stage::Finished:
                    return Step::Done;
            }
            return Step::NeedBytes;
        }
    }

    bool done() const noexcept { return stage_ == Stage::Finished; }

    // Whether the socket may serve the next request. Asked before the body is decoded: the
    // decision is about the bytes on the wire, and decoding rewrites the headers it reads.
    bool allows_reuse(bool keep_alive_enabled) const noexcept {
        // Leftover bytes would belong to a response this reader never asked for; framing the
        // next one past them is not something a caller signed up for.
        return keep_alive_enabled && framed_ && incoming_.size() == 0 &&
               connection_allows_reuse(http_1_0_, response_.headers);
    }

    HttpResponseMessage& response() noexcept { return response_; }
    const HttpResponseMessage& response() const noexcept { return response_; }

    // The codings the peer named, in the order it applied them; the caller undoes them once
    // the body is whole, because that is the layer that owns the decoders.
    const std::string& content_encoding() const noexcept { return content_encoding_; }

private:
    enum class Stage {
        Head,
        UntilClose,
        Length,
        ChunkSize,
        ChunkData,
        Trailers,
        Finished,
    };

    // A head that arrived whole. True when it was an interim answer that has been read past.
    Expected<bool> parse_head(std::string_view head, std::size_t header_end) {
        const std::size_t line_end = head.find("\r\n");
        const std::string_view status_line = head.substr(0, line_end);
        const std::size_t first_space = status_line.find(' ');
        if (first_space == std::string_view::npos) {
            return ErrorCode::HTTP_MALFORMED_RESPONSE;
        }
        const std::size_t second_space = status_line.find(' ', first_space + 1);
        if (second_space == std::string_view::npos) {
            return ErrorCode::HTTP_MALFORMED_RESPONSE;
        }

        const std::string_view version = status_line.substr(0, first_space);
        if (version.size() != 8 || version.substr(0, 5) != "HTTP/" || version[6] != '.' ||
            version[5] != '1' || (version[7] != '0' && version[7] != '1')) {
            return ErrorCode::HTTP_MALFORMED_RESPONSE;
        }
        // Read out here, not later: every view into the buffer dies with the next read, and a
        // body larger than the buffer takes several. The one bit the reuse rule needs from
        // the version is copied now, while the bytes are still the ones that arrived.
        http_1_0_ = version[7] == '0';

        const std::string_view status_text =
            status_line.substr(first_space + 1, second_space - first_space - 1);
        if (status_text.size() != 3) {
            return ErrorCode::HTTP_MALFORMED_RESPONSE;
        }
        int status = 0;
        for (const char character : status_text) {
            if (character < '0' || character > '9') {
                return ErrorCode::HTTP_MALFORMED_RESPONSE;
            }
            status = status * 10 + (character - '0');
        }
        const std::string_view reason = trim(status_line.substr(second_space + 1));

        HttpResponseMessage response;
        response.status = status;
        response.reason_phrase.assign(reason);

        std::size_t content_length = 0;
        bool has_content_length = false;
        bool chunked = false;
        bool unsupported_coding = false;
        // Kept as text and parsed once the head is done: the codings were applied in the
        // order the field lists them, so the order is part of the answer and cannot be
        // flattened into "any coding at all".
        std::string content_encoding;

        std::size_t offset = line_end == std::string_view::npos ? head.size() : line_end + 2;
        while (offset < head.size()) {
            const std::size_t next = head.find("\r\n", offset);
            const std::string_view line = head.substr(
                offset, next == std::string_view::npos ? head.size() - offset : next - offset);
            offset = next == std::string_view::npos ? head.size() : next + 2;
            if (line.empty()) {
                continue;
            }
            if (response.headers.size() >= limits_.max_header_count) {
                return ErrorCode::HTTP_TOO_MANY_HEADERS;
            }
            const std::size_t colon = line.find(':');
            if (colon == std::string_view::npos) {
                return ErrorCode::HTTP_MALFORMED_RESPONSE;
            }
            const std::string_view name = line.substr(0, colon);
            const std::string_view value = trim(line.substr(colon + 1));
            if (!is_http_token(name) || !is_http_field_value(value)) {
                return ErrorCode::HTTP_MALFORMED_RESPONSE;
            }
            if (HttpRequest::equals_ignore_case(name, "transfer-encoding")) {
                // Chunked is decoded below. Any other coding (gzip, deflate, ...) is a layer
                // this client does not undo, and handing the caller a body it thinks is plain
                // while it is still compressed is worse than saying so.
                std::size_t cursor = 0;
                while (cursor < value.size()) {
                    const std::size_t comma = value.find(',', cursor);
                    const std::string_view token = trim(
                        value.substr(cursor, comma == std::string_view::npos ? value.size() - cursor
                                                                             : comma - cursor));
                    if (HttpRequest::equals_ignore_case(token, "chunked")) {
                        chunked = true;
                    } else if (!token.empty() &&
                               !HttpRequest::equals_ignore_case(token, "identity")) {
                        unsupported_coding = true;
                    }
                    if (comma == std::string_view::npos) {
                        break;
                    }
                    cursor = comma + 1;
                }
            } else if (HttpRequest::equals_ignore_case(name, "content-length")) {
                if (has_content_length || value.empty()) {
                    return ErrorCode::HTTP_MALFORMED_RESPONSE;
                }
                std::size_t parsed = 0;
                for (const char character : value) {
                    if (character < '0' || character > '9') {
                        return ErrorCode::HTTP_MALFORMED_RESPONSE;
                    }
                    parsed = parsed * 10 + static_cast<std::size_t>(character - '0');
                    if (parsed > HTTP_MAX_RESPONSE_SIZE) {
                        return ErrorCode::HTTP_BODY_TOO_LARGE;
                    }
                }
                content_length = parsed;
                has_content_length = true;
            } else if (HttpRequest::equals_ignore_case(name, "content-encoding")) {
                if (!content_encoding.empty()) {
                    content_encoding.append(", ");
                }
                content_encoding.append(value);
            }
            response.headers.emplace_back(std::string(name), std::string(value));
        }

        // A `101` answer upgrades the connection to another protocol; the client has no
        // handshake to continue with, so refuse it explicitly. Anything else in the 1xx range
        // says the final answer is still coming: read past it, because handing an interim
        // document back as the answer would describe a response the peer never meant as its
        // last.
        if (status == 101) {
            return ErrorCode::HTTP_PROTOCOL_UNSUPPORTED;
        }
        if (status >= 100 && status < 200) {
            incoming_.consume(header_end + 4);
            response_ = HttpResponseMessage{};
            return true;
        }
        if (unsupported_coding) {
            return ErrorCode::HTTP_PROTOCOL_UNSUPPORTED;
        }

        // 204, 205 and 304 carry no body whatever their headers say, and reading one would
        // wait on bytes that are never coming -- 205 only names a length of zero. A HEAD
        // response is bodyless by definition, even when it advertises the Content-Length of
        // the body it did not send.
        const bool bodyless = status == codes::NO_CONTENT.code ||
                              status == codes::RESET_CONTENT.code ||
                              status == codes::NOT_MODIFIED.code || method_ == HttpMethod::HEAD;

        response_ = std::move(response);
        content_encoding_ = std::move(content_encoding);
        body_start_ = header_end + 4;

        if (bodyless) {
            response_.body.clear();
            incoming_.consume(body_start_);
            framed_ = true;
            stage_ = Stage::Finished;
            return false;
        }
        if (chunked) {
            chunked_ = true;
            cursor_ = body_start_;
            body_.clear();
            framed_ = true;
            stage_ = Stage::ChunkSize;
            return false;
        }
        if (!has_content_length) {
            framed_ = false;
            stage_ = Stage::UntilClose;
            return false;
        }
        content_length_ = content_length;
        framed_ = true;
        stage_ = Stage::Length;
        return false;
    }

    Expected<void> parse_trailer(std::string_view line) {
        trailer_bytes_ += line.size() + 2;
        if (line.empty()) {
            return {};
        }
        if (trailer_bytes_ > HTTP_MAX_TRAILER_BYTES ||
            response_.trailers.size() >= limits_.max_header_count) {
            return ErrorCode::HTTP_TOO_MANY_HEADERS;
        }
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos) {
            return ErrorCode::HTTP_MALFORMED_RESPONSE;
        }
        const std::string_view name = trim(line.substr(0, colon));
        const std::string_view value = trim(line.substr(colon + 1));
        if (!is_http_token(name) || !is_http_field_value(value)) {
            return ErrorCode::HTTP_MALFORMED_RESPONSE;
        }
        response_.trailers.emplace_back(std::string(name), std::string(value));
        return {};
    }

    static Expected<std::size_t> parse_chunk_size(std::string_view line) {
        // A chunk extension is legal and carries no meaning here.
        const std::size_t semicolon = line.find(';');
        if (semicolon != std::string_view::npos) {
            line = line.substr(0, semicolon);
        }
        line = trim(line);
        if (line.empty() || line.size() > 16) {
            return ErrorCode::HTTP_MALFORMED_RESPONSE;
        }
        std::size_t value = 0;
        for (const char character : line) {
            std::size_t digit = 0;
            if (character >= '0' && character <= '9') {
                digit = static_cast<std::size_t>(character - '0');
            } else if (character >= 'a' && character <= 'f') {
                digit = static_cast<std::size_t>(character - 'a') + 10;
            } else if (character >= 'A' && character <= 'F') {
                digit = static_cast<std::size_t>(character - 'A') + 10;
            } else {
                return ErrorCode::HTTP_MALFORMED_RESPONSE;
            }
            value = value * 16 + digit;
            if (value > HTTP_MAX_RESPONSE_SIZE) {
                return ErrorCode::HTTP_BODY_TOO_LARGE;
            }
        }
        return value;
    }

    HttpLimits limits_;
    HttpMethod method_;
    Buffer incoming_;
    HttpResponseMessage response_;
    std::string content_encoding_;
    std::string body_;
    Stage stage_ = Stage::Head;
    std::size_t body_start_ = 0;
    std::size_t content_length_ = 0;
    std::size_t chunk_size_ = 0;
    std::size_t cursor_ = 0;
    std::size_t trailer_bytes_ = 0;
    std::size_t interim_seen_ = 0;
    bool peer_closed_ = false;
    bool http_1_0_ = false;
    bool chunked_ = false;
    bool framed_ = false;
};

}  // namespace tinyrpc::http::internal

#endif  // TINYRPC_HTTP_INTERNAL_RESPONSE_READER_HPP
