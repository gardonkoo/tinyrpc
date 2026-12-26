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
#include "tinyrpc/util/base64.hpp"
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
// matters: a caller that got RESOURCE_EXHAUSTED back retries against the same peer with backoff,
// which is what the native protocol says with its own RESOURCE_EXHAUSTED, while UNAVAILABLE --
// the status this table answers a spend breaker with -- is the one that means another peer.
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

// The reverse: the code this framework's caller sees for a status a gRPC peer answered with.
//
// Three statuses have no counterpart in ErrorCode -- FAILED_PRECONDITION, ABORTED and DATA_LOSS
// describe conditions this framework does not distinguish -- and they land on INTERNAL_ERROR
// rather than growing the enum for a vocabulary nothing else here speaks. That is a lossy
// mapping on purpose, so the status itself is never thrown away: a caller that needs to tell
// them apart reads the GrpcStatus it was handed, and rpc::to_string(GrpcFailure) prints both,
// so a log line still says FAILED_PRECONDITION and not merely INTERNAL_ERROR.
//
// Everything grpc_status_from_error can produce round trips: for each of those statuses,
// grpc_status_from_error(error_from_grpc_status(s)) is s again. UNKNOWN is not one of them --
// that function has no case returning it -- which is why it is free to fall back the way the
// three above do.
inline ErrorCode error_from_grpc_status(GrpcStatus status) noexcept {
    switch (status) {
        case GrpcStatus::Ok:
            return ErrorCode::OK;
        case GrpcStatus::Cancelled:
            return ErrorCode::RPC_CANCELLED;
        case GrpcStatus::InvalidArgument:
            return ErrorCode::INVALID_ARGUMENT;
        case GrpcStatus::DeadlineExceeded:
            return ErrorCode::DEADLINE_EXCEEDED;
        case GrpcStatus::NotFound:
            return ErrorCode::NOT_FOUND;
        case GrpcStatus::AlreadyExists:
            return ErrorCode::ALREADY_EXISTS;
        case GrpcStatus::PermissionDenied:
            return ErrorCode::PERMISSION_DENIED;
        case GrpcStatus::ResourceExhausted:
            return ErrorCode::RESOURCE_EXHAUSTED;
        case GrpcStatus::OutOfRange:
            return ErrorCode::OUT_OF_RANGE;
        case GrpcStatus::Unimplemented:
            return ErrorCode::NOT_SUPPORTED;
        case GrpcStatus::Unavailable:
            // The one status a caller should retry against another node, which is exactly what
            // the load balancer counts this code as.
            return ErrorCode::NO_AVAILABLE_BACKEND;
        case GrpcStatus::Unauthenticated:
            return ErrorCode::UNAUTHENTICATED;
        case GrpcStatus::Unknown:
        case GrpcStatus::FailedPrecondition:
        case GrpcStatus::Aborted:
        case GrpcStatus::Internal:
        case GrpcStatus::DataLoss:
            return ErrorCode::INTERNAL_ERROR;
    }
    return ErrorCode::INTERNAL_ERROR;
}

// The four shapes a gRPC method can have. The wire does not carry this: a caller's frames look the
// same whether it sends one message or a hundred, so the shape lives in the proto and the endpoint
// has to be told it. Declared here, once per streaming route, it becomes something the transport
// can hold a caller to instead of a fact only the handler knows.
enum class GrpcMethodKind {
    // One request, one answer, and no stream at all. A path declared this way is not a streaming
    // route, and a caller that opens a stream on it is told so rather than served half a method.
    Unary = 0,
    // One request, any number of answers.
    ServerStreaming = 1,
    // Any number of requests, exactly one answer.
    ClientStreaming = 2,
    // Neither direction is bounded. The default, because it is the shape that constrains nothing.
    Bidi = 3,
};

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

// The prefix's flag has two values and no others: 0 for a message as it was written, 1 for one
// compressed with the encoding the headers named. A receiver that read any non-zero byte as
// "compressed" would hand bytes back under an encoding it never verified, and a caller has no way
// to notice that -- so the byte is judged here, once, for both directions.
inline bool valid_grpc_flag(std::uint8_t flag) noexcept {
    return flag <= 1U;
}

inline Expected<GrpcPrefix> parse_grpc_prefix(BufferView bytes) {
    if (bytes.size() < GRPC_PREFIX_SIZE) {
        return ErrorCode::TRUNCATED;
    }
    if (!valid_grpc_flag(bytes[0])) {
        return ErrorCode::GRPC_INVALID_MESSAGE;
    }
    GrpcPrefix prefix;
    prefix.compressed = bytes[0] == 1U;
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

// One entry of `google.rpc.Status.details`: a `google.protobuf.Any`, which is a type url that
// names a message and that message's own bytes. This layer never looks inside `value` -- it
// cannot, without the descriptor -- so it carries the pair and leaves the meaning to whoever
// wrote it and whoever asked for it.
struct GrpcStatusDetail {
    std::string type_url;
    std::string value;
};

// `google.rpc.Status`, the message `grpc-status-details-bin` carries: the same code and message
// the plain trailers state, plus the structured detail a string cannot hold. `code` repeats
// `grpc-status` because a peer may read either and the two must never disagree.
struct GrpcStatusDetails {
    GrpcStatus code = GrpcStatus::Ok;
    std::string message;
    std::vector<GrpcStatusDetail> details;
};

// What the handler answers. A non-OK status with an empty message is a Trailers-Only reply;
// a non-OK status with a message sends the message and then the status, which is what a
// handler that already started producing output would do.
struct GrpcReply {
    GrpcStatus status = GrpcStatus::Ok;
    std::string message;
    std::string status_message;
    // Structured detail for a failed call, rendered into `grpc-status-details-bin`. Empty --
    // the default -- sends no such trailer at all, so a reply that has nothing structured to
    // say puts exactly the bytes on the wire it always did.
    std::vector<GrpcStatusDetail> status_details;
    std::vector<std::pair<std::string, std::string>> metadata;
};

// How large a `google.rpc.Status` may be before it is dropped, and how many `Any` entries it may
// carry. Both are the receiver's budget as much as the sender's: a details trailer is a header
// value, every proxy in the path holds it, and 4 KiB is already eleven times a `grpc-message`.
// How many unread message bytes one streaming call may have queued for its handler. The normal
// backpressure is the peer's own window, which this endpoint only opens as the handler reads
// (see `GrpcStream::recv`); this bound is the backstop for a handler that never reads at all, and
// past it the message is refused and the call answered RESOURCE_EXHAUSTED.
inline constexpr std::size_t GRPC_STREAM_QUEUE_BYTES = 1024 * 1024;

// What one streaming answer may hold ahead of the peer's window. A bidirectional method writes
// while it reads, so the peer's window bounds what is on the wire and says nothing about what the
// endpoint remembers; this is the bound on the rest, and a write past it is refused rather than
// grown.
inline constexpr std::size_t GRPC_STREAM_PENDING_BYTES = 1024 * 1024;

inline constexpr std::size_t GRPC_STATUS_DETAILS_MAX_BYTES = 4096;
inline constexpr std::size_t GRPC_STATUS_DETAILS_MAX_ENTRIES = 16;

// The protobuf wire format of `google.rpc.Status`, written by hand because that is the whole
// dependency: three fields, two wire types, no descriptor, no runtime. Anything richer belongs
// to a real protobuf implementation on the handler's side of the seam, which is why `value`
// stays opaque here.
//
// The fields a default value would write are omitted, as every protobuf encoder does: a status
// of OK with no message and no details encodes to nothing at all, and a reader fills the
// defaults in.
inline void append_protobuf_varint(std::string& out, std::uint64_t value) {
    while (value > 0x7FU) {
        out.push_back(static_cast<char>((value & 0x7FU) | 0x80U));
        value >>= 7U;
    }
    out.push_back(static_cast<char>(value));
}

inline std::string encode_grpc_status_details(const GrpcStatusDetails& status) {
    std::string out;
    if (status.code != GrpcStatus::Ok) {
        out.push_back(static_cast<char>(0x08));  // field 1, varint: code
        append_protobuf_varint(out, static_cast<std::uint64_t>(status.code));
    }
    if (!status.message.empty()) {
        out.push_back(static_cast<char>(0x12));  // field 2, length delimited: message
        append_protobuf_varint(out, status.message.size());
        out.append(status.message);
    }
    for (const GrpcStatusDetail& detail : status.details) {
        std::string any;
        if (!detail.type_url.empty()) {
            any.push_back(static_cast<char>(0x0A));  // field 1, length delimited: type_url
            append_protobuf_varint(any, detail.type_url.size());
            any.append(detail.type_url);
        }
        if (!detail.value.empty()) {
            any.push_back(static_cast<char>(0x12));  // field 2, length delimited: value
            append_protobuf_varint(any, detail.value.size());
            any.append(detail.value);
        }
        out.push_back(static_cast<char>(0x1A));  // field 3, length delimited: details
        append_protobuf_varint(out, any.size());
        out.append(any);
    }
    return out;
}

// One varint, and how many bytes it took. TRUNCATED when the bytes run out mid field, and
// INVALID_ARGUMENT for an encoding longer than ten bytes, which no 64 bit value needs.
inline Expected<std::uint64_t> read_protobuf_varint(std::string_view bytes, std::size_t& offset) {
    std::uint64_t value = 0;
    for (unsigned shift = 0; shift < 70U; shift += 7U) {
        if (offset >= bytes.size()) {
            return ErrorCode::TRUNCATED;
        }
        const auto byte = static_cast<unsigned char>(bytes[offset]);
        ++offset;
        value |= static_cast<std::uint64_t>(byte & 0x7FU) << shift;
        if ((byte & 0x80U) == 0) {
            return value;
        }
    }
    return ErrorCode::INVALID_ARGUMENT;
}

// The bytes of a `grpc-status-details-bin` value, back into the message they describe.
//
// Bounded and strict in the same breath: the value may not exceed GRPC_STATUS_DETAILS_MAX_BYTES,
// may not carry more than GRPC_STATUS_DETAILS_MAX_ENTRIES details, and may not name a code that
// is not a gRPC status. A field this build does not know is skipped by its wire type, which is
// what keeps a newer server's Status readable here instead of turning it into a failed call.
inline Expected<GrpcStatusDetails> parse_grpc_status_details(BufferView bytes) {
    if (bytes.size() > GRPC_STATUS_DETAILS_MAX_BYTES) {
        return ErrorCode::LIMIT_EXCEEDED;
    }
    const std::string_view input = bytes.as_string_view();
    GrpcStatusDetails status;
    std::size_t offset = 0;
    while (offset < input.size()) {
        const auto tag = read_protobuf_varint(input, offset);
        if (!tag.has_value()) {
            return tag.error();
        }
        const std::uint32_t field = static_cast<std::uint32_t>(tag.value() >> 3U);
        const std::uint32_t wire_type = static_cast<std::uint32_t>(tag.value() & 0x07U);
        if (wire_type == 0) {
            const auto value = read_protobuf_varint(input, offset);
            if (!value.has_value()) {
                return value.error();
            }
            if (field != 1) {
                continue;  // an unknown varint field, skipped as protobuf asks
            }
            if (value.value() > static_cast<std::uint64_t>(GrpcStatus::Unauthenticated)) {
                return ErrorCode::INVALID_ARGUMENT;
            }
            status.code = static_cast<GrpcStatus>(value.value());
            continue;
        }
        if (wire_type != 2) {
            // 64 bit, 32 bit and the deprecated groups are not fields Status has, and a sender
            // that mixes them in is not describing a status this endpoint can read.
            return ErrorCode::INVALID_ARGUMENT;
        }
        const auto length = read_protobuf_varint(input, offset);
        if (!length.has_value()) {
            return length.error();
        }
        if (length.value() > input.size() - offset) {
            return ErrorCode::TRUNCATED;
        }
        const std::string_view chunk = input.substr(offset, length.value());
        offset += length.value();
        if (field == 2) {
            status.message = std::string(chunk);
            continue;
        }
        if (field != 3) {
            continue;  // an unknown length delimited field
        }
        if (status.details.size() >= GRPC_STATUS_DETAILS_MAX_ENTRIES) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        GrpcStatusDetail detail;
        std::size_t inner = 0;
        while (inner < chunk.size()) {
            const auto inner_tag = read_protobuf_varint(chunk, inner);
            if (!inner_tag.has_value()) {
                return inner_tag.error();
            }
            const std::uint32_t inner_field = static_cast<std::uint32_t>(inner_tag.value() >> 3U);
            if (static_cast<std::uint32_t>(inner_tag.value() & 0x07U) != 2) {
                return ErrorCode::INVALID_ARGUMENT;
            }
            const auto inner_length = read_protobuf_varint(chunk, inner);
            if (!inner_length.has_value()) {
                return inner_length.error();
            }
            if (inner_length.value() > chunk.size() - inner) {
                return ErrorCode::TRUNCATED;
            }
            const std::string_view inner_chunk = chunk.substr(inner, inner_length.value());
            inner += inner_length.value();
            if (inner_field == 1) {
                detail.type_url = std::string(inner_chunk);
            } else if (inner_field == 2) {
                detail.value = std::string(inner_chunk);
            }
        }
        status.details.push_back(std::move(detail));
    }
    return status;
}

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

// True when a Status carrying these details fits the trailer budget. The endpoint asks before it
// builds the reply, so an oversized Status is dropped and counted rather than discarded in
// silence -- truncating a protobuf message would produce bytes that decode to something else.
inline bool grpc_status_details_fit(GrpcStatus status, std::string_view message,
                                    const std::vector<GrpcStatusDetail>& details) {
    if (details.empty()) {
        return true;
    }
    if (details.size() > GRPC_STATUS_DETAILS_MAX_ENTRIES) {
        return false;
    }
    GrpcStatusDetails rich;
    rich.code = status;
    // The Status repeats the code and message the plain trailers state, and the two must agree
    // byte for byte. The message therefore travels through the same percent-encoding the
    // `grpc-message` header does and back, which is what makes "the same text" true even when
    // the cap shortened one of them.
    rich.message = decode_grpc_message_text(encode_grpc_message_text(message));
    rich.details = details;
    return encode_grpc_status_details(rich).size() <= GRPC_STATUS_DETAILS_MAX_BYTES;
}

// The two headers a Trailers-Only reply carries beyond `:status` and `content-type`, plus the
// rich status when the handler had one to give.
//
// `grpc-status-details-bin` is base64 of a `google.rpc.Status`, because a header field carries
// text and the message carries bytes. It is only sent when there are details: an error that is
// fully described by its code and message puts nothing extra on the wire, which is every error
// this build raised before this existed.
inline std::vector<std::pair<std::string, std::string>> grpc_trailers(
    GrpcStatus status, std::string_view message,
    const std::vector<GrpcStatusDetail>& details = {}) {
    std::vector<std::pair<std::string, std::string>> trailers;
    trailers.emplace_back("grpc-status", std::to_string(static_cast<std::uint32_t>(status)));
    if (!message.empty()) {
        trailers.emplace_back("grpc-message", encode_grpc_message_text(message));
    }
    if (details.empty() || !grpc_status_details_fit(status, message, details)) {
        return trailers;
    }
    GrpcStatusDetails rich;
    rich.code = status;
    rich.message = decode_grpc_message_text(encode_grpc_message_text(message));
    rich.details = details;
    const std::string bytes = encode_grpc_status_details(rich);
    trailers.emplace_back("grpc-status-details-bin", base64_encode(BufferView(bytes)));
    return trailers;
}

}  // namespace tinyrpc::http2

#endif  // TINYRPC_HTTP2_GRPC_HPP