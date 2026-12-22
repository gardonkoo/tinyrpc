#ifndef TINYRPC_HTTP_HTTP_STREAM_HPP
#define TINYRPC_HTTP_HTTP_STREAM_HPP

#include <cstddef>
#include <string>
#include <string_view>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http/body.hpp"
#include "tinyrpc/http/http_message.hpp"

namespace tinyrpc::http {

// What a streaming answer needs from the connection underneath it. The connection owns the
// socket and the buffers, so it lends those four verbs and nothing else: an interface rather
// than a friend declaration keeps the stream testable without a socket and keeps the
// connection's own bookkeeping to itself.
class HttpStreamSink {
public:
    HttpStreamSink() = default;
    HttpStreamSink(const HttpStreamSink&) = delete;
    HttpStreamSink& operator=(const HttpStreamSink&) = delete;
    virtual ~HttpStreamSink() = default;

    // Queues wire bytes. False means the connection is gone and nothing more can be written.
    virtual bool append(std::string_view bytes) = 0;
    // Pushes what is queued at the socket. False means the connection is gone.
    virtual bool flush() = 0;
    // Bytes queued but not yet taken by the socket.
    virtual std::size_t backlog() const = 0;
    // The answer cannot be finished; close the connection rather than send half of it.
    virtual void abandon() = 0;
};

// A handler writes the answer as it produces it: the head goes out first, the body in pieces,
// and the framing tells the peer where the pieces end.
//
// The reason this exists at all is that a whole-response API cannot answer a question whose
// answer is not ready yet -- an event feed, a large download, a health trace. `HttpResponse`
// stays the right shape for everything that fits in one buffer, and this is the other shape,
// with the same framing rules because both go through the body seam.
class HttpStream {
public:
    // `head_only` is a HEAD answer: the peer must not receive a body byte, so the writes are
    // accepted and dropped, and the framing still names what a GET would have sent.
    HttpStream(HttpStreamSink& sink, bool head_only, int minor_version, bool keep_alive,
               BodyLimits limits = BodyLimits{});

    // Writes the status line and the headers and pushes them out. Called once, and the reason
    // it is separate from the first write is the peer's: an event feed that says nothing for a
    // while has still answered, and a proxy that waited would have timed out.
    Expected<void> start(HttpStatus status, std::string_view content_type);

    // One piece of the body. Chunk framing is added here, at the size the seam's limits name,
    // so a handler can hand over whatever it has without thinking about the wire.
    Expected<void> write(std::string_view bytes);

    // Ends the body, with trailers when the framing allows them.
    Expected<void> finish(const HttpTrailerList& trailers = HttpTrailerList{});

    // Gives up on an answer that cannot be ended: the connection closes rather than send half
    // of one. Used when the handler throws after the head has gone out.
    void abandon() { sink_.abandon(); }

    bool started() const noexcept { return started_; }
    bool finished() const noexcept { return finished_; }

private:
    // Moves what the seam framed into the connection, then pushes it. A peer slower than the
    // handler shows up here: once the queued bytes pass one whole-response budget, the stream
    // refuses more instead of holding an unbounded tail.
    Expected<void> pump();

    HttpStreamSink& sink_;
    BodyWriter body_{FramingPolicy::CHUNKED};
    bool head_only_ = false;
    int minor_version_ = 1;
    bool keep_alive_ = true;
    bool started_ = false;
    bool finished_ = false;
};

inline HttpStream::HttpStream(HttpStreamSink& sink, bool head_only, int minor_version,
                              bool keep_alive, BodyLimits limits)
    : sink_(sink),
      body_(FramingPolicy::CHUNKED, 0, limits),
      head_only_(head_only),
      minor_version_(minor_version),
      keep_alive_(keep_alive) {}

inline Expected<void> HttpStream::start(HttpStatus status, std::string_view content_type) {
    if (started_) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    std::string head;
    head.reserve(160);
    head += minor_version_ >= 1 ? "HTTP/1.1 " : "HTTP/1.0 ";
    head += std::to_string(status.code);
    head += ' ';
    head += status.phrase;
    head += "\r\n";
    if (!content_type.empty()) {
        if (!is_http_field_value(content_type)) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        head += "Content-Type: ";
        head += content_type;
        head += "\r\n";
    }
    // No length: the chunks carry the framing, which is the whole point of streaming. A peer
    // that cannot read chunked has no way to be told about a body nobody has counted.
    head += "Transfer-Encoding: chunked\r\n";
    head += "Server: tinyrpc\r\n";
    head += keep_alive_ ? "Connection: keep-alive\r\n" : "Connection: close\r\n";
    head += "\r\n";
    if (!sink_.append(head)) {
        return ErrorCode::CONNECTION_CLOSED;
    }
    started_ = true;
    if (!sink_.flush()) {
        return ErrorCode::CONNECTION_CLOSED;
    }
    return Expected<void>{};
}

inline Expected<void> HttpStream::write(std::string_view bytes) {
    if (!started_ || finished_) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    if (head_only_) {
        // A HEAD answer names the framing a GET would have used and sends none of it.
        return Expected<void>{};
    }
    const Expected<void> written = body_.write(bytes);
    if (!written) {
        return written.error();
    }
    return pump();
}

inline Expected<void> HttpStream::finish(const HttpTrailerList& trailers) {
    if (!started_ || finished_) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    if (!head_only_) {
        const Expected<void> ended = body_.finish(trailers);
        if (!ended) {
            return ended.error();
        }
    }
    finished_ = true;
    return pump();
}

inline Expected<void> HttpStream::pump() {
    const std::string_view queued = body_.pending();
    if (!queued.empty()) {
        if (!sink_.append(queued)) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        body_.consume(queued.size());
    }
    if (!sink_.flush()) {
        return ErrorCode::CONNECTION_CLOSED;
    }
    if (sink_.backlog() > HTTP_MAX_RESPONSE_SIZE) {
        // The peer is slower than the handler. One whole-response budget is the most this
        // connection will hold on its behalf; past that the handler is told to stop, and the
        // connection closes rather than growing a tail nobody reads.
        return ErrorCode::RESOURCE_EXHAUSTED;
    }
    return Expected<void>{};
}

}  // namespace tinyrpc::http

#endif  // TINYRPC_HTTP_HTTP_STREAM_HPP
