#ifndef TINYRPC_HTTP2_INTERNAL_GRPC_COMPRESSION_HPP
#define TINYRPC_HTTP2_INTERNAL_GRPC_COMPRESSION_HPP

#include <cstddef>
#include <string>
#include <string_view>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/http2/grpc.hpp"

namespace tinyrpc::http2::internal {

// Message compression, as gRPC negotiates it: two headers and the five byte prefix's flag.
//
// The three answers this file produces are deliberately not the same answer:
//
//   * a request whose body is not compressed is fine whatever `grpc-encoding` says, because
//     the header names the encoding a peer *may* use and a message that skipped it is still
//     a message;
//   * a compressed request this endpoint can decode is decoded, bounded;
//   * a compressed request this endpoint cannot decode is UNIMPLEMENTED -- the peer asked
//     for a feature this binary does not have, which is what that status means -- while a
//     compressed request that names no usable encoding at all is INVALID_ARGUMENT, because
//     the peer contradicted itself and no encoding choice would have helped.
//
// Replies are chosen the other way round: the caller's `grpc-accept-encoding`, what this
// build actually speaks, and whether the message is worth the framing, in that order. A
// caller that never sent the header is never sent a compressed reply, which is the property
// that keeps a small client that predates this file working unchanged.

inline bool ascii_equal_folded(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.size(); ++index) {
        const auto a = static_cast<unsigned char>(left[index]);
        const auto b = static_cast<unsigned char>(right[index]);
        const auto lower_a = (a >= 'A' && a <= 'Z') ? static_cast<unsigned char>(a - 'A' + 'a') : a;
        const auto lower_b = (b >= 'A' && b <= 'Z') ? static_cast<unsigned char>(b - 'A' + 'a') : b;
        if (lower_a != lower_b) {
            return false;
        }
    }
    return true;
}

// True for the encoding that means "no encoding". Empty counts: a header that names nothing
// names the one thing that is always available.
inline bool is_identity_encoding(std::string_view encoding) noexcept {
    return encoding.empty() || ascii_equal_folded(encoding, "identity");
}

// One name out of a comma separated list, compared without case and without the optional
// whitespace either side. A `;` parameter -- `gzip;q=0` from an HTTP/1 habit -- is dropped
// with the token that carries it: gRPC itself never qualifies an entry, and pretending to
// understand a quality weight here would be a promise this transport does not keep.
inline bool list_contains_folded(std::string_view list, std::string_view name) noexcept {
    std::size_t begin = 0;
    while (begin <= list.size()) {
        std::size_t end = list.find(',', begin);
        if (end == std::string_view::npos) {
            end = list.size();
        }
        std::string_view token = list.substr(begin, end - begin);
        const std::size_t parameter = token.find(';');
        if (parameter != std::string_view::npos) {
            token = token.substr(0, parameter);
        }
        while (!token.empty() && (token.front() == ' ' || token.front() == '\t')) {
            token.remove_prefix(1);
        }
        while (!token.empty() && (token.back() == ' ' || token.back() == '\t')) {
            token.remove_suffix(1);
        }
        if (!token.empty() && ascii_equal_folded(token, name)) {
            return true;
        }
        begin = end + 1;
    }
    return false;
}

// The verdict on one request's compressed flag, before a single byte is decoded.
struct RequestCompression {
    // Decode the payload with the endpoint's compressor before dispatch.
    bool decode = false;
    // OK to proceed; anything else is the status the call is answered with, and nothing runs.
    GrpcStatus refusal = GrpcStatus::Ok;
    // The `grpc-message` for a refusal, empty when there is none.
    std::string reason;
};

// `supported` is the encoding this endpoint speaks, empty when it speaks none. The flag is
// the authority on whether the body is compressed, and the header only on how: that is the
// order the wire puts them in, and reading the header as the authority would let a peer send
// plain bytes under a header that claims otherwise and have them decoded as garbage.
inline RequestCompression decide_request_compression(bool compressed, std::string_view encoding,
                                                     std::string_view supported) {
    RequestCompression decision;
    if (!compressed) {
        return decision;
    }
    if (is_identity_encoding(encoding)) {
        decision.refusal = GrpcStatus::InvalidArgument;
        decision.reason = "compressed message without a grpc-encoding";
        return decision;
    }
    if (!is_identity_encoding(supported) && ascii_equal_folded(encoding, supported)) {
        decision.decode = true;
        return decision;
    }
    decision.refusal = GrpcStatus::Unimplemented;
    decision.reason =
        "grpc-encoding \"" + std::string(encoding) + "\" is not supported by this endpoint";
    return decision;
}

// The encoding one reply should carry. `accept` is the caller's `grpc-accept-encoding` as it
// arrived, empty when it sent none.
//
// A message below RPC_COMPRESSION_MIN_PAYLOAD_SIZE is never compressed: gzip on a forty byte
// reply spends more bytes on the wrapper than it saves, and the same threshold already
// decides this for the frame codec, so the two transports do not disagree about "small".
inline std::string_view choose_reply_encoding(std::string_view accept, std::string_view supported,
                                              std::size_t message_size) noexcept {
    if (is_identity_encoding(supported)) {
        return "identity";
    }
    if (message_size < RPC_COMPRESSION_MIN_PAYLOAD_SIZE) {
        return "identity";
    }
    if (!list_contains_folded(accept, supported) && !list_contains_folded(accept, "*")) {
        return "identity";
    }
    return supported;
}

}  // namespace tinyrpc::http2::internal

#endif  // TINYRPC_HTTP2_INTERNAL_GRPC_COMPRESSION_HPP
