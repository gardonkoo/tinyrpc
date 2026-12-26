#ifndef TINYRPC_ERROR_CODE_HPP
#define TINYRPC_ERROR_CODE_HPP

#include <cstdint>
#include <string_view>

namespace tinyrpc {

// All framework failures are reported through error codes. Business code paths
// never rely on C++ exceptions; errors travel through Expected<T, ErrorCode>.
enum class ErrorCode : std::uint16_t {
    OK = 0,

    // Generic argument and state errors.
    INVALID_ARGUMENT = 1,
    OUT_OF_RANGE = 2,
    NOT_FOUND = 3,
    ALREADY_EXISTS = 4,
    NOT_SUPPORTED = 5,
    RESOURCE_EXHAUSTED = 6,
    INTERNAL_ERROR = 7,

    // Buffer and parsing errors.
    BUFFER_TOO_SMALL = 20,
    TRUNCATED = 21,
    MALFORMED_VARINT = 22,
    VALUE_OVERFLOW = 23,
    LIMIT_EXCEEDED = 24,
    PARSE_ERROR = 25,

    // Frame protocol errors.
    MALFORMED_FRAME = 40,
    UNSUPPORTED_FRAME_TYPE = 41,
    UNSUPPORTED_VERSION = 42,
    // The CRC-32 in the frame header did not match the bytes that carried it: the frame was
    // corrupted on the way here, which is a different thing from a peer that spoke the
    // protocol badly.
    FRAME_CHECKSUM_MISMATCH = 43,

    // Configuration errors.
    CONFIG_PARSE_ERROR = 60,
    CONFIG_KEY_NOT_FOUND = 61,
    CONFIG_VALUE_OUT_OF_RANGE = 62,
    CONFIG_READ_ONLY = 63,
    CONFIG_TYPE_MISMATCH = 64,

    // Network and IO errors.
    CONNECTION_CLOSED = 80,
    CONNECTION_TIMEOUT = 81,
    IO_ERROR = 82,
    ADDRESS_IN_USE = 83,
    ADDRESS_INVALID = 84,
    WOULD_BLOCK = 85,
    // The TLS handshake finished on an application protocol this endpoint does not speak. Kept
    // apart from HTTP2_PROTOCOL_ERROR, which is a peer that broke the framing after both sides
    // agreed to speak HTTP/2: here no frame was ever sent or read.
    TLS_ALPN_MISMATCH = 86,

    // RPC level errors.
    SERVICE_NOT_FOUND = 100,
    METHOD_NOT_FOUND = 101,
    DEADLINE_EXCEEDED = 102,
    OVERLOADED = 103,
    CIRCUIT_OPEN = 104,
    NO_AVAILABLE_BACKEND = 105,
    RPC_CANCELLED = 106,
    // The caller did not prove who it is, or proved it with a credential this
    // server does not accept. Kept apart from INVALID_ARGUMENT because it is the
    // one refusal a caller is expected to act on: retrying it unchanged can only
    // fail again.
    UNAUTHENTICATED = 107,
    // The caller proved who it is and is still not allowed to run this method. Kept apart
    // from UNAUTHENTICATED because the only useful reaction differs: repeating the call
    // with the same credential fails identically, so a caller should stop rather than
    // reconnect, and an operator reading an audit line can tell a wrong token from a
    // token that was simply not granted the scope.
    PERMISSION_DENIED = 108,

    // Message serialization errors.
    MESSAGE_INVALID_TAG = 120,
    MESSAGE_INVALID_WIRE_TYPE = 121,
    MESSAGE_WIRE_TYPE_MISMATCH = 122,
    MESSAGE_MISSING_REQUIRED_FIELD = 123,
    MESSAGE_VALUE_TYPE_MISMATCH = 124,

    // IDL compiler errors.
    IDL_SYNTAX_ERROR = 140,
    IDL_DUPLICATE_SYMBOL = 141,
    IDL_UNKNOWN_TYPE = 142,
    IDL_INVALID_FIELD_NUMBER = 143,
    IDL_DUPLICATE_FIELD = 144,
    IDL_CYCLIC_MESSAGE = 145,
    IDL_INVALID_MAP_KEY_TYPE = 146,
    IDL_INVALID_ONEOF_MEMBER = 147,
    // A field took a number or a name an earlier revision reserved. Kept apart from
    // IDL_DUPLICATE_FIELD because the fix differs: the clash is between a live field and
    // the reserved list, not between two live fields.
    IDL_RESERVED_CONFLICT = 148,
    // An import could not be resolved: the loader refused the path, the chain is a cycle,
    // or the document carries imports and the call provided no loader.
    IDL_IMPORT_FAILED = 149,
    // Two enum values share a number without `option allow_alias = true;`. Kept apart
    // from IDL_DUPLICATE_SYMBOL, which is about two values sharing a name.
    IDL_DUPLICATE_ENUM_VALUE = 150,
    // The first proto3 enum value is not zero.
    IDL_INVALID_ENUM_VALUE = 151,

    // Async logger errors.
    LOG_SINK_OPEN_FAILED = 160,

    // Thread pool errors.
    THREAD_POOL_NOT_RUNNING = 170,

    // 180 was MEMORY_POOL_INVALID_BLOCK. It retired with the memory pool, and the number is
    // not reused: a code that once meant one thing must not quietly start meaning another.

    // Network and reactor errors.
    SOCKET_IO_ERROR = 200,

    // HTTP admin interface errors.
    HTTP_MALFORMED_REQUEST = 210,
    HTTP_HEADER_TOO_LARGE = 211,
    HTTP_BODY_TOO_LARGE = 212,
    HTTP_METHOD_NOT_ALLOWED = 213,
    HTTP_TOO_MANY_HEADERS = 214,

    // Synchronous HTTP client errors.
    HTTP_CONNECTION_REFUSED = 215,
    HTTP_PROTOCOL_UNSUPPORTED = 216,
    HTTP_PARTIAL_RESPONSE = 217,
    HTTP_MALFORMED_RESPONSE = 218,
    // The redirect budget ran out, or the chain revisited a target it had already
    // followed. Both are the same answer to the caller: this chain does not terminate.
    HTTP_TOO_MANY_REDIRECTS = 219,

    // HTTP/2 and gRPC interop errors.
    // A frame the protocol does not allow: a bad length, a stream id in a frame that
    // cannot carry one, a padding field longer than the payload.
    HTTP2_MALFORMED_FRAME = 220,
    // The peer broke a connection level rule -- a missing or wrong preface, a
    // CONTINUATION that does not follow its HEADERS, a settings ack carrying a payload.
    HTTP2_PROTOCOL_ERROR = 221,
    // The HPACK block could not be decoded: a bad index, a truncated string, a Huffman
    // code that never resolves into a symbol.
    HTTP2_COMPRESSION_ERROR = 222,
    // A frame arrived for a stream that is not open, or a stream was reset by the peer.
    HTTP2_STREAM_ERROR = 223,
    // The five byte gRPC prefix described a message this endpoint cannot accept: a
    // compressed flag it does not decode, or a length past the message budget.
    GRPC_INVALID_MESSAGE = 224,
    // The request named a path but not `application/grpc`, so it is an HTTP request to
    // a gRPC service and is answered with 415 instead of a status code.
    GRPC_UNSUPPORTED_CONTENT_TYPE = 225,
    // A redirect pointed at another host:port. This client is bound to one endpoint, so
    // following it would silently change who the request is addressed to.
    HTTP_REDIRECT_CROSS_ORIGIN = 226,
    // The response body arrived under a coding this client never advertised and has no decoder
    // for. Distinct from a malformed response: the peer's bytes may be perfectly valid, they
    // are simply written in a language this endpoint does not speak, and the fix is a decoder
    // or an advertisement rather than a parser.
    HTTP_UNSUPPORTED_CONTENT_CODING = 227,
};

inline std::string_view to_string(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::OK:
            return "OK";
        case ErrorCode::INVALID_ARGUMENT:
            return "INVALID_ARGUMENT";
        case ErrorCode::OUT_OF_RANGE:
            return "OUT_OF_RANGE";
        case ErrorCode::NOT_FOUND:
            return "NOT_FOUND";
        case ErrorCode::ALREADY_EXISTS:
            return "ALREADY_EXISTS";
        case ErrorCode::NOT_SUPPORTED:
            return "NOT_SUPPORTED";
        case ErrorCode::RESOURCE_EXHAUSTED:
            return "RESOURCE_EXHAUSTED";
        case ErrorCode::INTERNAL_ERROR:
            return "INTERNAL_ERROR";
        case ErrorCode::BUFFER_TOO_SMALL:
            return "BUFFER_TOO_SMALL";
        case ErrorCode::TRUNCATED:
            return "TRUNCATED";
        case ErrorCode::MALFORMED_VARINT:
            return "MALFORMED_VARINT";
        case ErrorCode::VALUE_OVERFLOW:
            return "VALUE_OVERFLOW";
        case ErrorCode::LIMIT_EXCEEDED:
            return "LIMIT_EXCEEDED";
        case ErrorCode::PARSE_ERROR:
            return "PARSE_ERROR";
        case ErrorCode::MALFORMED_FRAME:
            return "MALFORMED_FRAME";
        case ErrorCode::UNSUPPORTED_FRAME_TYPE:
            return "UNSUPPORTED_FRAME_TYPE";
        case ErrorCode::UNSUPPORTED_VERSION:
            return "UNSUPPORTED_VERSION";
        case ErrorCode::FRAME_CHECKSUM_MISMATCH:
            return "FRAME_CHECKSUM_MISMATCH";
        case ErrorCode::CONFIG_PARSE_ERROR:
            return "CONFIG_PARSE_ERROR";
        case ErrorCode::CONFIG_KEY_NOT_FOUND:
            return "CONFIG_KEY_NOT_FOUND";
        case ErrorCode::CONFIG_VALUE_OUT_OF_RANGE:
            return "CONFIG_VALUE_OUT_OF_RANGE";
        case ErrorCode::CONFIG_READ_ONLY:
            return "CONFIG_READ_ONLY";
        case ErrorCode::CONFIG_TYPE_MISMATCH:
            return "CONFIG_TYPE_MISMATCH";
        case ErrorCode::CONNECTION_CLOSED:
            return "CONNECTION_CLOSED";
        case ErrorCode::CONNECTION_TIMEOUT:
            return "CONNECTION_TIMEOUT";
        case ErrorCode::IO_ERROR:
            return "IO_ERROR";
        case ErrorCode::ADDRESS_IN_USE:
            return "ADDRESS_IN_USE";
        case ErrorCode::ADDRESS_INVALID:
            return "ADDRESS_INVALID";
        case ErrorCode::WOULD_BLOCK:
            return "WOULD_BLOCK";
        case ErrorCode::TLS_ALPN_MISMATCH:
            return "TLS_ALPN_MISMATCH";
        case ErrorCode::SERVICE_NOT_FOUND:
            return "SERVICE_NOT_FOUND";
        case ErrorCode::METHOD_NOT_FOUND:
            return "METHOD_NOT_FOUND";
        case ErrorCode::DEADLINE_EXCEEDED:
            return "DEADLINE_EXCEEDED";
        case ErrorCode::OVERLOADED:
            return "OVERLOADED";
        case ErrorCode::CIRCUIT_OPEN:
            return "CIRCUIT_OPEN";
        case ErrorCode::NO_AVAILABLE_BACKEND:
            return "NO_AVAILABLE_BACKEND";
        case ErrorCode::RPC_CANCELLED:
            return "RPC_CANCELLED";
        case ErrorCode::UNAUTHENTICATED:
            return "UNAUTHENTICATED";
        case ErrorCode::PERMISSION_DENIED:
            return "PERMISSION_DENIED";
        case ErrorCode::MESSAGE_INVALID_TAG:
            return "MESSAGE_INVALID_TAG";
        case ErrorCode::MESSAGE_INVALID_WIRE_TYPE:
            return "MESSAGE_INVALID_WIRE_TYPE";
        case ErrorCode::MESSAGE_WIRE_TYPE_MISMATCH:
            return "MESSAGE_WIRE_TYPE_MISMATCH";
        case ErrorCode::MESSAGE_MISSING_REQUIRED_FIELD:
            return "MESSAGE_MISSING_REQUIRED_FIELD";
        case ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH:
            return "MESSAGE_VALUE_TYPE_MISMATCH";
        case ErrorCode::IDL_SYNTAX_ERROR:
            return "IDL_SYNTAX_ERROR";
        case ErrorCode::IDL_DUPLICATE_SYMBOL:
            return "IDL_DUPLICATE_SYMBOL";
        case ErrorCode::IDL_UNKNOWN_TYPE:
            return "IDL_UNKNOWN_TYPE";
        case ErrorCode::IDL_INVALID_FIELD_NUMBER:
            return "IDL_INVALID_FIELD_NUMBER";
        case ErrorCode::IDL_DUPLICATE_FIELD:
            return "IDL_DUPLICATE_FIELD";
        case ErrorCode::IDL_CYCLIC_MESSAGE:
            return "IDL_CYCLIC_MESSAGE";
        case ErrorCode::LOG_SINK_OPEN_FAILED:
            return "LOG_SINK_OPEN_FAILED";
        case ErrorCode::THREAD_POOL_NOT_RUNNING:
            return "THREAD_POOL_NOT_RUNNING";
        case ErrorCode::SOCKET_IO_ERROR:
            return "SOCKET_IO_ERROR";
        case ErrorCode::HTTP_MALFORMED_REQUEST:
            return "HTTP_MALFORMED_REQUEST";
        case ErrorCode::HTTP_HEADER_TOO_LARGE:
            return "HTTP_HEADER_TOO_LARGE";
        case ErrorCode::HTTP_BODY_TOO_LARGE:
            return "HTTP_BODY_TOO_LARGE";
        case ErrorCode::HTTP_METHOD_NOT_ALLOWED:
            return "HTTP_METHOD_NOT_ALLOWED";
        case ErrorCode::HTTP_TOO_MANY_HEADERS:
            return "HTTP_TOO_MANY_HEADERS";
        case ErrorCode::IDL_INVALID_MAP_KEY_TYPE:
            return "IDL_INVALID_MAP_KEY_TYPE";
        case ErrorCode::IDL_INVALID_ONEOF_MEMBER:
            return "IDL_INVALID_ONEOF_MEMBER";
        case ErrorCode::IDL_RESERVED_CONFLICT:
            return "IDL_RESERVED_CONFLICT";
        case ErrorCode::IDL_IMPORT_FAILED:
            return "IDL_IMPORT_FAILED";
        case ErrorCode::IDL_DUPLICATE_ENUM_VALUE:
            return "IDL_DUPLICATE_ENUM_VALUE";
        case ErrorCode::IDL_INVALID_ENUM_VALUE:
            return "IDL_INVALID_ENUM_VALUE";
        case ErrorCode::HTTP_CONNECTION_REFUSED:
            return "HTTP_CONNECTION_REFUSED";
        case ErrorCode::HTTP_PROTOCOL_UNSUPPORTED:
            return "HTTP_PROTOCOL_UNSUPPORTED";
        case ErrorCode::HTTP_PARTIAL_RESPONSE:
            return "HTTP_PARTIAL_RESPONSE";
        case ErrorCode::HTTP_MALFORMED_RESPONSE:
            return "HTTP_MALFORMED_RESPONSE";
        case ErrorCode::HTTP_TOO_MANY_REDIRECTS:
            return "HTTP_TOO_MANY_REDIRECTS";
        case ErrorCode::HTTP_REDIRECT_CROSS_ORIGIN:
            return "HTTP_REDIRECT_CROSS_ORIGIN";
        case ErrorCode::HTTP_UNSUPPORTED_CONTENT_CODING:
            return "HTTP_UNSUPPORTED_CONTENT_CODING";
        case ErrorCode::HTTP2_MALFORMED_FRAME:
            return "HTTP2_MALFORMED_FRAME";
        case ErrorCode::HTTP2_PROTOCOL_ERROR:
            return "HTTP2_PROTOCOL_ERROR";
        case ErrorCode::HTTP2_COMPRESSION_ERROR:
            return "HTTP2_COMPRESSION_ERROR";
        case ErrorCode::HTTP2_STREAM_ERROR:
            return "HTTP2_STREAM_ERROR";
        case ErrorCode::GRPC_INVALID_MESSAGE:
            return "GRPC_INVALID_MESSAGE";
        case ErrorCode::GRPC_UNSUPPORTED_CONTENT_TYPE:
            return "GRPC_UNSUPPORTED_CONTENT_TYPE";
    }
    return "UNKNOWN_ERROR";
}

inline constexpr bool is_ok(ErrorCode code) noexcept {
    return code == ErrorCode::OK;
}

inline constexpr bool is_error(ErrorCode code) noexcept {
    return code != ErrorCode::OK;
}

}  // namespace tinyrpc

#endif  // TINYRPC_ERROR_CODE_HPP
