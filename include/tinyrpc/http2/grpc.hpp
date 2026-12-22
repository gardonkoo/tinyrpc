#ifndef TINYRPC_HTTP2_GRPC_HPP
#define TINYRPC_HTTP2_GRPC_HPP

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/internal/hpack.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::http2 {

// gRPC over HTTP/2, the part that is not frame plumbing: the five byte message prefix, the
// status codes, and the mapping between our own ErrorCode and theirs.
//
// A gRPC unary call is one HTTP/2 stream: HEADERS naming `:path /service/method` and
// `content-type application/grpc`, one DATA frame whose body is the length prefixed
// message, then the server's HEADERS (200 + content-type), one DATA with the length
// prefixed reply, and a trailing HEADERS carrying `grpc-status`. A call that fails before
// producing a message answers Trailers-Only: a single HEADERS with the status and
// END_STREAM, which is what every client understands without a body to skip.

inline constexpr std::string_view GRPC_CONTENT_TYPE = "application/grpc";

// Largest message either direction, the payload behind the prefix.
inline constexpr std::size_t GRPC_MESSAGE_LIMIT = GRPC_MAX_MESSAGE_SIZE;

// The status numbers are gRPC's own: a client reads them by number, so they are spelled out
// here rather than derived from our error enum.
enum class GrpcStatus : std::uint32_t {
    Ok = 0,
    Cancelled = 1,
    Unknown = 2,
    InvalidArgument = 3,
    DeadlineExceeded = 4,
    NotFound = 5,
    AlreadyExists = 6,
    PermissionDenied = 7,
    ResourceExhausted = 8,
    FailedPrecondition = 9,
    Aborted = 10,
    OutOfRange = 11,
    Unimplemented = 12,
    Internal = 13,
    Unavailable = 14,
    DataLoss = 15,
    Unauthenticated = 16,
};

inline std::string_view grpc_status_name(GrpcStatus status) noexcept {
    switch (status) {
        case GrpcStatus::Ok:
            return "OK";
        case GrpcStatus::Cancelled:
            return "CANCELLED";
        case GrpcStatus::Unknown:
            return "UNKNOWN";
        case GrpcStatus::InvalidArgument:
            return "INVALID_ARGUMENT";
        case GrpcStatus::DeadlineExceeded:
            return "DEADLINE_EXCEEDED";
        case GrpcStatus::NotFound:
            return "NOT_FOUND";
        case GrpcStatus::AlreadyExists:
            return "ALREADY_EXISTS";
        case GrpcStatus::PermissionDenied:
            return "PERMISSION_DENIED";
        case GrpcStatus::ResourceExhausted:
            return "RESOURCE_EXHAUSTED";
        case GrpcStatus::FailedPrecondition:
            return "FAILED_PRECONDITION";
        case GrpcStatus::Aborted:
            return "ABORTED";
        case GrpcStatus::OutOfRange:
            return "OUT_OF_RANGE";
        case GrpcStatus::Unimplemented:
            return "UNIMPLEMENTED";
        case GrpcStatus::Internal:
            return "INTERNAL";
        case GrpcStatus::Unavailable:
            return "UNAVAILABLE";
        case GrpcStatus::DataLoss:
            return "DATA_LOSS";
        case GrpcStatus::Unauthenticated:
            return "UNAUTHENTICATED";
    }
    return "UNKNOWN";
}

// The status a caller sees for one of our failures. The two vocabularies overlap where it
// matters: a caller that got RESOURCE_EXHAUSTED back retries with backoff, exactly as it
// would for OVERLOADED on the native protocol.
inline GrpcStatus grpc_status_from_error(ErrorCode error) noexcept {
    switch (error) {
        case ErrorCode::OK:
            return GrpcStatus::Ok;
        case ErrorCode::INVALID_ARGUMENT:
        case ErrorCode::OUT_OF_RANGE:
        case ErrorCode::MALFORMED_FRAME:
        case ErrorCode::PARSE_ERROR:
        case ErrorCode::MESSAGE_INVALID_TAG:
        case ErrorCode::MESSAGE_INVALID_WIRE_TYPE:
        case ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH:
        case ErrorCode::GRPC_INVALID_MESSAGE:
        // A body that stops before its own length prefix is complete: the peer sent it, so
        // the fault is the caller's, not ours.
        case ErrorCode::TRUNCATED:
            return GrpcStatus::InvalidArgument;
        case ErrorCode::NOT_FOUND:
        case ErrorCode::SERVICE_NOT_FOUND:
        case ErrorCode::METHOD_NOT_FOUND:
        case ErrorCode::CONFIG_KEY_NOT_FOUND:
            return GrpcStatus::NotFound;
        case ErrorCode::ALREADY_EXISTS:
        case ErrorCode::IDL_DUPLICATE_SYMBOL:
        case ErrorCode::IDL_DUPLICATE_FIELD:
            return GrpcStatus::AlreadyExists;
        case ErrorCode::UNAUTHENTICATED:
            return GrpcStatus::Unauthenticated;
        case ErrorCode::PERMISSION_DENIED:
        case ErrorCode::CONFIG_READ_ONLY:
            return GrpcStatus::PermissionDenied;
        case ErrorCode::RESOURCE_EXHAUSTED:
        case ErrorCode::LIMIT_EXCEEDED:
        case ErrorCode::OVERLOADED:
        case ErrorCode::BUFFER_TOO_SMALL:
            return GrpcStatus::ResourceExhausted;
        case ErrorCode::DEADLINE_EXCEEDED:
        case ErrorCode::CONNECTION_TIMEOUT:
            return GrpcStatus::DeadlineExceeded;
        case ErrorCode::RPC_CANCELLED:
            return GrpcStatus::Cancelled;
        case ErrorCode::CIRCUIT_OPEN:
        case ErrorCode::NO_AVAILABLE_BACKEND:
        case ErrorCode::CONNECTION_CLOSED:
        case ErrorCode::HTTP_CONNECTION_REFUSED:
            return GrpcStatus::Unavailable;
        case ErrorCode::NOT_SUPPORTED:
        case ErrorCode::UNSUPPORTED_FRAME_TYPE:
        case ErrorCode::UNSUPPORTED_VERSION:
        case ErrorCode::GRPC_UNSUPPORTED_CONTENT_TYPE:
            return GrpcStatus::Unimplemented;
        default:
            return GrpcStatus::Internal;
    }
}

inline constexpr std::size_t GRPC_PREFIX_SIZE = 5;

// The five byte prefix: one compressed flag, then the message length in four bytes.
//
// The flag is reported, not judged. Whether a compressed body may arrive at all is a question
// about `grpc-encoding` and about what this build can decode, and neither is visible from the
// bytes: the parser answers what the wire says and leaves the verdict to the endpoint, which
// does hold both (http2/internal/grpc_compression.hpp). Refusing here would also refuse a
// request the endpoint can legitimately decode.
//
// `length` counts the bytes in DATA, which for a compressed message is the compressed size:
// the limit is therefore on what a peer may send, and the decompressed size is bounded
// separately where it is decoded.
struct GrpcPrefix {
    bool compressed = false;
    std::uint32_t length = 0;
};

inline Expected<GrpcPrefix> parse_grpc_prefix(BufferView bytes) {
    if (bytes.size() < GRPC_PREFIX_SIZE) {
        return ErrorCode::TRUNCATED;
    }
    GrpcPrefix prefix;
    prefix.compressed = bytes[0] != 0;
    prefix.length = (static_cast<std::uint32_t>(bytes[1]) << 24U) |
                    (static_cast<std::uint32_t>(bytes[2]) << 16U) |
                    (static_cast<std::uint32_t>(bytes[3]) << 8U) |
                    static_cast<std::uint32_t>(bytes[4]);
    if (prefix.length > GRPC_MESSAGE_LIMIT) {
        return ErrorCode::LIMIT_EXCEEDED;
    }
    return prefix;
}

// The length the prefix declares, without judging it.
//
// A receiver that already holds five bytes knows how large the message will be, so it can
// refuse an oversized one before buffering the rest -- which is the difference between
// holding a stream budget that a peer fills and a stream budget that a peer cannot. The
// verdict on the prefix itself stays in parse_grpc_prefix; this answers only "how many bytes".
inline Expected<std::uint32_t> peek_grpc_length(BufferView bytes) {
    if (bytes.size() < GRPC_PREFIX_SIZE) {
        return ErrorCode::TRUNCATED;
    }
    return (static_cast<std::uint32_t>(bytes[1]) << 24U) |
           (static_cast<std::uint32_t>(bytes[2]) << 16U) |
           (static_cast<std::uint32_t>(bytes[3]) << 8U) | static_cast<std::uint32_t>(bytes[4]);
}

// Prefixes `message` the way a gRPC peer expects to find it in DATA. `compressed` says the
// bytes are already in the encoding the reply's `grpc-encoding` names; the flag and that
// header are one statement in two places, and setting one without the other is how a peer
// ends up decoding plain bytes.
inline std::string encode_grpc_message(BufferView message, bool compressed) {
    std::string out;
    out.reserve(GRPC_PREFIX_SIZE + message.size());
    out.push_back(static_cast<char>(compressed ? 1 : 0));
    const std::uint32_t length = static_cast<std::uint32_t>(message.size());
    out.push_back(static_cast<char>((length >> 24U) & 0xFFU));
    out.push_back(static_cast<char>((length >> 16U) & 0xFFU));
    out.push_back(static_cast<char>((length >> 8U) & 0xFFU));
    out.push_back(static_cast<char>(length & 0xFFU));
    out.append(message.as_string_view());
    return out;
}

// The same for a message that travels as it is, which is still every message this build
// sends unless an endpoint was handed a compressor.
inline std::string encode_grpc_message(BufferView message) {
    return encode_grpc_message(message, false);
}

// What a handler may ask about the call it is running, and the one part of that call which
// changes while it runs. A deadline cannot take a handler off its thread -- on a pool the thread
// belongs to the next call the moment this one stops looking -- so the deadline reaches a long
// handler through here: it reads remaining_ms(), or polls cancelled(), and returns. The endpoint
// answers the stream at the deadline whether or not the handler ever looked.
//
// Sharing it is what makes that safe: the reactor gives up on a call whose deadline passed while
// its handler still runs, and the request the handler holds must keep the state alive rather than
// point at a stream that has been erased.
class CallContext {
public:
    CallContext() = default;

    CallContext(const CallContext&) = delete;
    CallContext& operator=(const CallContext&) = delete;

    // True once the call stopped being worth finishing: the peer reset the stream, its connection
    // closed, or the deadline passed and the endpoint answered in the handler's place.
    bool cancelled() const noexcept { return cancelled_.load(std::memory_order_acquire); }

    // Milliseconds until the deadline, floored at zero, or empty when this call has none -- the
    // case for a peer that sent no `grpc-timeout` and an endpoint with no fallback configured.
    std::optional<std::int64_t> remaining_ms() const noexcept {
        const std::uint64_t deadline = deadline_ms_.load(std::memory_order_acquire);
        if (deadline == 0) {
            return std::nullopt;
        }
        const std::uint64_t now = now_ms();
        return deadline > now ? static_cast<std::int64_t>(deadline - now) : 0;
    }

    bool has_deadline() const noexcept { return deadline_ms_.load(std::memory_order_acquire) != 0; }

private:
    // The endpoint's two moves, and only its own: arming the deadline when the call is dispatched,
    // and declaring the call over when the stream or the connection goes. A handler that could
    // cancel its own call would only be telling itself, so these stay out of reach.
    friend class Http2Server;

    explicit CallContext(std::uint64_t deadline_ms) : deadline_ms_(deadline_ms) {}

    void cancel() noexcept { cancelled_.store(true, std::memory_order_release); }

    static std::uint64_t now_ms() noexcept {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
    }

    std::atomic<std::uint64_t> deadline_ms_{0};
    std::atomic<bool> cancelled_{false};
};

// One call, as the handler sees it. `path` is the raw `:path` value, so a handler that
// serves `/tinyrpc.Echo/Once` can dispatch on it; `message` is the payload with the prefix
// already removed.
struct GrpcRequest {
    std::string path;
    std::string message;
    std::vector<HeaderField> metadata;
    // Empty when the call has no deadline: the handler then has nothing to observe and nothing
    // extra was allocated for it, which is the shape an inline handler was before deadlines
    // existed.
    std::shared_ptr<CallContext> context;
};

// What the handler answers. A non-OK status with an empty message is a Trailers-Only reply;
// a non-OK status with a message sends the message and then the status, which is what a
// handler that already started producing output would do.
struct GrpcReply {
    GrpcStatus status = GrpcStatus::Ok;
    std::string message;
    std::string status_message;
    std::vector<std::pair<std::string, std::string>> metadata;
};

// Largest `grpc-message` on the wire, counted after percent-encoding. The cap bounds what
// one failing call can put in a trailer; it is not a protocol limit.
inline constexpr std::size_t GRPC_MESSAGE_TEXT_LIMIT = 128;

// The text a `grpc-message` trailer carries. The gRPC wire format percent-encodes the
// message: a byte outside 0x20-0x7E, and the percent sign itself, go out as three
// characters, so a client that decodes the field reads the text it was given rather than
// a placeholder for it. Output stops at GRPC_MESSAGE_TEXT_LIMIT and never cuts an escape
// in half.
inline std::string encode_grpc_message_text(std::string_view message) {
    static constexpr char HEX[] = "0123456789ABCDEF";
    std::string out;
    for (const char character : message) {
        const auto byte = static_cast<unsigned char>(character);
        const bool plain = byte >= 0x20U && byte <= 0x7EU && byte != '%';
        if (out.size() + (plain ? 1U : 3U) > GRPC_MESSAGE_TEXT_LIMIT) {
            break;
        }
        if (plain) {
            out.push_back(character);
            continue;
        }
        out.push_back('%');
        out.push_back(HEX[byte >> 4U]);
        out.push_back(HEX[byte & 0x0FU]);
    }
    return out;
}

// The text a `grpc-message` trailer carried, with its percent escapes decoded. An escape
// that is not two hex digits, or a percent sign with nothing after it, is left as written,
// the way gRPC's own implementations read the field.
inline std::string decode_grpc_message_text(std::string_view text) {
    const auto digit = [](char character) -> int {
        const auto byte = static_cast<unsigned char>(character);
        if (byte >= '0' && byte <= '9') {
            return byte - '0';
        }
        if (byte >= 'A' && byte <= 'F') {
            return byte - 'A' + 10;
        }
        if (byte >= 'a' && byte <= 'f') {
            return byte - 'a' + 10;
        }
        return -1;
    };
    std::string out;
    out.reserve(text.size());
    for (std::size_t index = 0; index < text.size(); ++index) {
        if (text[index] == '%' && index + 2U < text.size()) {
            const int high = digit(text[index + 1U]);
            const int low = digit(text[index + 2U]);
            if (high >= 0 && low >= 0) {
                out.push_back(static_cast<char>(static_cast<unsigned char>((high << 4) | low)));
                index += 2U;
                continue;
            }
        }
        out.push_back(text[index]);
    }
    return out;
}

// The two headers a Trailers-Only reply carries beyond `:status` and `content-type`.
inline std::vector<std::pair<std::string, std::string>> grpc_trailers(GrpcStatus status,
                                                                      std::string_view message) {
    std::vector<std::pair<std::string, std::string>> trailers;
    trailers.emplace_back("grpc-status", std::to_string(static_cast<std::uint32_t>(status)));
    if (!message.empty()) {
        trailers.emplace_back("grpc-message", encode_grpc_message_text(message));
    }
    return trailers;
}

}  // namespace tinyrpc::http2

#endif  // TINYRPC_HTTP2_GRPC_HPP