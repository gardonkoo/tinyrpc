#ifndef TINYRPC_HTTP_BODY_HPP
#define TINYRPC_HTTP_BODY_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/util/buffer.hpp"

namespace tinyrpc::http {

// A field name is a token: letters, digits and the handful of punctuation marks the
// grammar reserves. Anything else -- a space, a separator, an obs-text byte -- is how a
// header line tries to be two headers to one parser and one to another.
//
// These predicates live here rather than beside the head parser because the trailer
// parser needs the same rules and this is the lower of the two layers: the head parser
// includes this header, not the other way round.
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

// How one message body is delimited on the wire. The head parser decides this from the
// head it just read, and from then on every layer below -- the server read loop, the
// response writer, the client send and receive paths -- moves bytes according to this
// value instead of repeating "does Transfer-Encoding say chunked" at each site. Keeping
// the decision in one place is what makes a fifth framing (an upgrade) an enumerator
// rather than a second branch in five files.
enum class FramingPolicy : std::uint8_t {
    CONTENT_LENGTH,   // `Content-Length: n`; exactly n bytes follow
    CHUNKED,          // `Transfer-Encoding: chunked`; sizes and trailers on the wire
    CLOSE_DELIMITED,  // neither header; the body ends when the peer closes
    BODYLESS,         // nothing follows the head, and any following byte is the next message
    UPGRADE,          // bytes stop being HTTP bodies and belong to the upgraded protocol
};

inline std::string_view to_string(FramingPolicy policy) noexcept {
    switch (policy) {
        case FramingPolicy::CONTENT_LENGTH:
            return "content-length";
        case FramingPolicy::CHUNKED:
            return "chunked";
        case FramingPolicy::CLOSE_DELIMITED:
            return "close-delimited";
        case FramingPolicy::BODYLESS:
            return "bodyless";
        case FramingPolicy::UPGRADE:
            return "upgrade";
    }
    return "unknown";
}

// The bounds one body seam holds itself to. The defaults are the compile-time limits, so
// a caller that does not care keeps the deployed behaviour, and a deployment that wants a
// different trade-off between memory and message size passes its own set.
struct BodyLimits {
    std::size_t max_body_size = HTTP_MAX_BODY_SIZE;
    // The largest slice one write() call puts on the wire as a single chunk. Smaller
    // chunks cost framing bytes; larger ones hold a longer tail in the peer's parser.
    std::size_t max_chunk_size = HTTP_MAX_BODY_CHUNK_SIZE;
    std::size_t max_chunk_extension_bytes = HTTP_MAX_CHUNK_EXTENSION_BYTES;
    std::size_t max_trailer_bytes = HTTP_MAX_TRAILER_BYTES;
    std::size_t max_trailer_count = HTTP_MAX_TRAILER_COUNT;
};

// One decoded piece of a body. `data` is empty only on the final piece, where `end` is
// true. The view names bytes inside the source Buffer the caller passed in: it stays
// valid until that buffer is appended to again, so a caller copies what it keeps before
// it reads more.
struct BodyChunk {
    std::string_view data;
    bool end = false;
};

using HttpTrailerList = std::vector<std::pair<std::string, std::string>>;

// Reads one body out of a byte stream, whatever framing the head declared.
//
// The reader never asks for a byte it does not need and never consumes a byte it has not
// decoded, so the bytes that follow a body (the next pipelined request, or the first
// frame of an upgraded protocol) are left in the source buffer exactly where the next
// layer expects them. `next()` returns TRUNCATED when the source holds only a prefix of
// what the current piece needs; a caller reading from a socket turns that into "read
// more", which is the same contract the head parser already uses.
class BodyReader {
public:
    explicit BodyReader(FramingPolicy policy, std::size_t content_length = 0,
                        BodyLimits limits = BodyLimits{})
        : policy_(policy), limits_(limits), remaining_(content_length) {}

    FramingPolicy policy() const noexcept { return policy_; }

    // True once every byte of the body has been decoded. A close-delimited body is never
    // complete until the caller says the peer is done; see finish().
    bool ended() const noexcept { return ended_; }

    // Payload bytes handed back so far, framing bytes excluded.
    std::size_t body_bytes() const noexcept { return body_bytes_; }

    // Trailer fields of a chunked body, in wire order. Empty for every other framing.
    const HttpTrailerList& trailers() const noexcept { return trailers_; }

    // Decodes the next piece out of `source`, consuming exactly the bytes that piece
    // occupies on the wire (for a chunked body: the size line, the payload and the
    // trailing CRLF; for a zero-size chunk: the last-chunk line and its trailers).
    Expected<BodyChunk> next(Buffer& source);

    // Marks a close-delimited or upgrade body complete, once the caller has seen the peer
    // close (or the connection changed protocol). Any other framing ends on its own, so
    // calling this before that point is a caller bug, not a peer error.
    Expected<void> finish();

private:
    Expected<BodyChunk> next_content_length(Buffer& source);
    Expected<BodyChunk> next_chunked(Buffer& source);
    Expected<BodyChunk> next_until_close(Buffer& source);
    Expected<BodyChunk> read_trailers(Buffer& source, std::size_t offset);
    Expected<BodyChunk> accept(std::string_view data, bool end);

    FramingPolicy policy_;
    BodyLimits limits_;
    std::size_t remaining_ = 0;   // content-length bytes not yet handed back
    std::size_t body_bytes_ = 0;  // payload bytes handed back so far
    bool ended_ = false;
    HttpTrailerList trailers_;
};

// Writes one body into the connection's outgoing bytes, whatever framing the head
// declared. `pending()` is what the connection still owes the peer and `consume()` is how
// it reports what it managed to write, the same handshake the response buffer already
// uses, so a partially flushed body needs no second code path.
class BodyWriter {
public:
    explicit BodyWriter(FramingPolicy policy, std::size_t content_length = 0,
                        BodyLimits limits = BodyLimits{})
        : policy_(policy), limits_(limits), declared_(content_length) {}

    FramingPolicy policy() const noexcept { return policy_; }

    bool ended() const noexcept { return ended_; }

    // Payload bytes accepted so far, framing bytes excluded.
    std::size_t body_bytes() const noexcept { return body_bytes_; }

    // Appends `data` to the pending wire bytes, adding chunk framing when the policy says
    // so. A write that would exceed the declared Content-Length is a caller bug: the head
    // has already promised the peer a size, so the only honest thing left is to refuse.
    Expected<void> write(std::string_view data);

    // Ends the body, emitting the last chunk and any trailers for a chunked body. Trailers
    // on any other framing are refused: the peer would never read them.
    Expected<void> finish(const HttpTrailerList& trailers = HttpTrailerList{});

    std::string_view pending() const noexcept { return std::string_view(out_).substr(offset_); }

    void consume(std::size_t bytes) noexcept {
        const std::size_t limit = out_.size();
        offset_ = bytes > limit - offset_ ? limit : offset_ + bytes;
        if (offset_ == limit) {
            out_.clear();
            offset_ = 0;
        }
    }

private:
    Expected<void> append_chunk(std::string_view piece);

    FramingPolicy policy_;
    BodyLimits limits_;
    std::size_t declared_ = 0;    // Content-Length total, when the head promised one
    std::size_t body_bytes_ = 0;  // payload bytes accepted so far
    std::string out_;             // wire bytes the connection has not taken yet
    std::size_t offset_ = 0;
    bool ended_ = false;
};

inline Expected<BodyChunk> BodyReader::accept(std::string_view data, bool end) {
    body_bytes_ += data.size();
    if (body_bytes_ > limits_.max_body_size) {
        return ErrorCode::HTTP_BODY_TOO_LARGE;
    }
    if (end) {
        ended_ = true;
    }
    return BodyChunk{data, end};
}

inline Expected<BodyChunk> BodyReader::next(Buffer& source) {
    if (ended_) {
        return BodyChunk{std::string_view{}, true};
    }
    switch (policy_) {
        case FramingPolicy::BODYLESS:
            // Nothing follows the head, so nothing is consumed: the bytes already buffered
            // are the next request, and the server parses them from the same buffer.
            ended_ = true;
            return BodyChunk{std::string_view{}, true};
        case FramingPolicy::CONTENT_LENGTH:
            return next_content_length(source);
        case FramingPolicy::CHUNKED:
            return next_chunked(source);
        case FramingPolicy::CLOSE_DELIMITED:
        case FramingPolicy::UPGRADE:
            return next_until_close(source);
    }
    return ErrorCode::HTTP_PROTOCOL_UNSUPPORTED;
}

inline Expected<BodyChunk> BodyReader::next_content_length(Buffer& source) {
    if (remaining_ == 0) {
        return accept(std::string_view{}, true);
    }
    const std::string_view text = source.as_string_view();
    if (text.empty()) {
        return ErrorCode::TRUNCATED;
    }
    const std::size_t take = remaining_ < text.size() ? remaining_ : text.size();
    const std::string_view data = text.substr(0, take);
    source.consume(take);
    remaining_ -= take;
    if (body_bytes_ + data.size() > limits_.max_body_size) {
        return ErrorCode::HTTP_BODY_TOO_LARGE;
    }
    return accept(data, remaining_ == 0);
}

inline Expected<BodyChunk> BodyReader::next_until_close(Buffer& source) {
    const std::string_view text = source.as_string_view();
    if (text.empty()) {
        // The peer has not closed yet, and only closing ends this body.
        return ErrorCode::TRUNCATED;
    }
    source.consume(text.size());
    return accept(text, false);
}

inline Expected<BodyChunk> BodyReader::next_chunked(Buffer& source) {
    const std::string_view text = source.as_string_view();
    const std::size_t size_line_end = text.find("\r\n");
    if (size_line_end == std::string_view::npos) {
        // A size line that cannot fit in the extension budget with no CRLF in sight is not
        // a prefix of a valid chunk; it is a peer that stopped making sense.
        if (text.size() > limits_.max_chunk_extension_bytes + 16) {
            return ErrorCode::HTTP_MALFORMED_REQUEST;
        }
        return ErrorCode::TRUNCATED;
    }

    std::string_view size_field = text.substr(0, size_line_end);
    const std::size_t semicolon = size_field.find(';');
    if (semicolon != std::string_view::npos) {
        const std::string_view extension = size_field.substr(semicolon + 1);
        if (extension.size() > limits_.max_chunk_extension_bytes) {
            return ErrorCode::HTTP_BODY_TOO_LARGE;
        }
        size_field = size_field.substr(0, semicolon);
    }
    if (size_field.empty() || size_field.size() > 16) {
        return ErrorCode::HTTP_MALFORMED_REQUEST;
    }

    std::size_t chunk_size = 0;
    for (const char character : size_field) {
        std::size_t digit = 0;
        if (character >= '0' && character <= '9') {
            digit = static_cast<std::size_t>(character - '0');
        } else if (character >= 'a' && character <= 'f') {
            digit = static_cast<std::size_t>(character - 'a') + 10;
        } else if (character >= 'A' && character <= 'F') {
            digit = static_cast<std::size_t>(character - 'A') + 10;
        } else {
            return ErrorCode::HTTP_MALFORMED_REQUEST;
        }
        chunk_size = chunk_size * 16 + digit;
        // Checked per digit: a 16-digit field would otherwise wrap before the check.
        if (chunk_size > limits_.max_body_size) {
            return ErrorCode::HTTP_BODY_TOO_LARGE;
        }
    }

    if (chunk_size == 0) {
        return read_trailers(source, size_line_end + 2);
    }

    const std::size_t data_start = size_line_end + 2;
    if (text.size() < data_start + chunk_size + 2) {
        return ErrorCode::TRUNCATED;
    }
    if (text.compare(data_start + chunk_size, 2, "\r\n") != 0) {
        return ErrorCode::HTTP_MALFORMED_REQUEST;
    }
    const std::string_view data = text.substr(data_start, chunk_size);
    source.consume(data_start + chunk_size + 2);
    return accept(data, false);
}

inline Expected<BodyChunk> BodyReader::read_trailers(Buffer& source, std::size_t offset) {
    const std::string_view text = source.as_string_view();
    HttpTrailerList parsed;
    std::size_t cursor = offset;
    std::size_t trailer_bytes = 0;
    for (;;) {
        const std::size_t line_end = text.find("\r\n", cursor);
        if (line_end == std::string_view::npos) {
            if (trailer_bytes + text.size() - cursor > limits_.max_trailer_bytes + 2) {
                return ErrorCode::HTTP_BODY_TOO_LARGE;
            }
            return ErrorCode::TRUNCATED;
        }
        if (line_end == cursor) {
            // The blank line ends the body. Everything after it belongs to the next
            // message, so it stays in the buffer.
            source.consume(line_end + 2);
            trailers_ = std::move(parsed);
            ended_ = true;
            return BodyChunk{std::string_view{}, true};
        }
        const std::string_view line = text.substr(cursor, line_end - cursor);
        trailer_bytes += line.size() + 2;
        if (trailer_bytes > limits_.max_trailer_bytes) {
            return ErrorCode::HTTP_BODY_TOO_LARGE;
        }
        if (parsed.size() >= limits_.max_trailer_count) {
            return ErrorCode::HTTP_TOO_MANY_HEADERS;
        }
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos) {
            return ErrorCode::HTTP_MALFORMED_REQUEST;
        }
        const std::string_view name = line.substr(0, colon);
        std::string_view value = line.substr(colon + 1);
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
            value.remove_prefix(1);
        }
        while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
            value.remove_suffix(1);
        }
        if (!is_http_token(name) || !is_http_field_value(value)) {
            return ErrorCode::HTTP_MALFORMED_REQUEST;
        }
        parsed.emplace_back(std::string(name), std::string(value));
        cursor = line_end + 2;
    }
}

inline Expected<void> BodyReader::finish() {
    if (ended_) {
        return Expected<void>{};
    }
    if (policy_ != FramingPolicy::CLOSE_DELIMITED && policy_ != FramingPolicy::UPGRADE) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    ended_ = true;
    return Expected<void>{};
}

inline Expected<void> BodyWriter::append_chunk(std::string_view piece) {
    constexpr std::string_view HEX_DIGITS = "0123456789abcdef";
    char digits[16] = {};
    std::size_t count = 0;
    for (std::size_t value = piece.size(); value != 0; value /= 16) {
        digits[count++] = HEX_DIGITS[value % 16];
    }
    if (count == 0) {
        digits[count++] = HEX_DIGITS[0];
    }
    while (count > 0) {
        out_.push_back(digits[--count]);
    }
    out_ += "\r\n";
    out_.append(piece.data(), piece.size());
    out_ += "\r\n";
    return Expected<void>{};
}

inline Expected<void> BodyWriter::write(std::string_view data) {
    if (ended_) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    if (body_bytes_ + data.size() > limits_.max_body_size) {
        return ErrorCode::HTTP_BODY_TOO_LARGE;
    }
    switch (policy_) {
        case FramingPolicy::BODYLESS:
            if (!data.empty()) {
                return ErrorCode::INVALID_ARGUMENT;
            }
            break;
        case FramingPolicy::CONTENT_LENGTH:
            if (body_bytes_ + data.size() > declared_) {
                return ErrorCode::INVALID_ARGUMENT;
            }
            out_.append(data.data(), data.size());
            break;
        case FramingPolicy::CHUNKED:
            for (std::size_t cursor = 0; cursor < data.size();) {
                const std::size_t left = data.size() - cursor;
                const std::size_t take =
                    left < limits_.max_chunk_size ? left : limits_.max_chunk_size;
                (void)append_chunk(data.substr(cursor, take));
                cursor += take;
            }
            break;
        case FramingPolicy::CLOSE_DELIMITED:
        case FramingPolicy::UPGRADE:
            out_.append(data.data(), data.size());
            break;
    }
    body_bytes_ += data.size();
    return Expected<void>{};
}

inline Expected<void> BodyWriter::finish(const HttpTrailerList& trailers) {
    if (ended_) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    if (policy_ != FramingPolicy::CHUNKED && !trailers.empty()) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    if (policy_ == FramingPolicy::CONTENT_LENGTH && body_bytes_ != declared_) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    if (policy_ == FramingPolicy::CHUNKED) {
        // Validated before a byte is emitted: a refused trailer must not leave the peer
        // with a half-written last chunk.
        if (trailers.size() > limits_.max_trailer_count) {
            return ErrorCode::HTTP_TOO_MANY_HEADERS;
        }
        std::size_t trailer_bytes = 0;
        for (const auto& field : trailers) {
            if (!is_http_token(field.first) || !is_http_field_value(field.second)) {
                return ErrorCode::INVALID_ARGUMENT;
            }
            trailer_bytes += field.first.size() + field.second.size() + 4;
            if (trailer_bytes > limits_.max_trailer_bytes) {
                return ErrorCode::HTTP_BODY_TOO_LARGE;
            }
        }
        out_ += "0\r\n";
        for (const auto& field : trailers) {
            out_ += field.first;
            out_ += ": ";
            out_ += field.second;
            out_ += "\r\n";
        }
        out_ += "\r\n";
    }
    ended_ = true;
    return Expected<void>{};
}

}  // namespace tinyrpc::http

#endif  // TINYRPC_HTTP_BODY_HPP
