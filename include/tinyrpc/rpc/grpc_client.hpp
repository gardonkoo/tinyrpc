#ifndef TINYRPC_RPC_GRPC_CLIENT_HPP
#define TINYRPC_RPC_GRPC_CLIENT_HPP

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/client.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/internal/hpack.hpp"
#include "tinyrpc/rpc/peer_metadata.hpp"
#include "tinyrpc/trace/context.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::rpc {

// What a gRPC call failed with, in both vocabularies at once.
//
// `code` is what the rest of this framework speaks -- a breaker votes on it, a retry policy
// reads it, an operator greps for it -- and `status` is what the peer actually said. The two are
// not in bijection: FAILED_PRECONDITION, ABORTED and DATA_LOSS have no ErrorCode of their own and
// land on INTERNAL_ERROR, so a log line built from `code` alone could not tell three different
// outages apart. Keeping the status beside it is what makes those three readable again, and
// to_string(GrpcFailure) prints both for exactly that reason.
//
// `status` and `status_message` are empty when the call never reached a peer -- a path this
// client refused to build, a connection that was already closed, a compressor that failed on the
// request. Both describe what a peer said, so inventing either would put words in the mouth of one
// that never answered; a local failure is told apart by its code alone, and INVALID_ARGUMENT here
// has exactly one cause.
struct GrpcFailure {
    ErrorCode code = ErrorCode::INTERNAL_ERROR;
    std::optional<http2::GrpcStatus> status;
    std::string status_message;
    std::optional<http2::GrpcStatusDetails> status_details;
    std::vector<std::pair<std::string, std::string>> trailers;
};

// `INTERNAL_ERROR (gRPC FAILED_PRECONDITION): <grpc-message>`, or just the code and its message
// when the code already says what the status said -- `NOT_FOUND (gRPC NOT_FOUND)` is the same word
// twice, and a log line that repeats itself teaches a reader to skip it. The bracket appears only
// where the two vocabularies disagree, which is exactly the case worth reading: one INTERNAL_ERROR
// is three different statuses and nothing else tells them apart.
inline std::string to_string(const GrpcFailure& failure) {
    std::string text(::tinyrpc::to_string(failure.code));
    if (failure.status.has_value() &&
        http2::grpc_status_from_error(failure.code) != *failure.status) {
        text.append(" (gRPC ");
        text.append(http2::grpc_status_name(*failure.status));
        text.push_back(')');
    }
    if (!failure.status_message.empty()) {
        text.append(": ");
        text.append(failure.status_message);
    }
    return text;
}

// One answered call. `message` is the payload without the five byte prefix, exactly the bytes the
// handler wrote, and `trailers` is the peer's whole trailing block: which trailer matters is the
// application's business, not this layer's.
struct GrpcReply {
    std::string message;
    std::optional<http2::GrpcStatusDetails> status_details;
    std::vector<std::pair<std::string, std::string>> trailers;
};

// gRPC as a caller: `/package.Service/Method` in, one answer out, a failure that carries both
// vocabularies. The mirror of GrpcBridge, and deliberately only the mirror -- the connection, the
// preface, the windows and the trailers are http2::Client's, which this borrows instead of
// wrapping a second time. A client that owned its connection would be a second place where
// reconnect policy lives, and the two would drift.
// What a call may say besides its message. `metadata` is the caller's own headers and goes
// through PeerMetadata, so a pseudo header, a connection specific field or a `grpc-*` one is
// dropped by the same rules the server applies to a peer's -- a caller cannot smuggle a second
// deadline past the one this call was given. `auth_token` is rendered as
// `authorization: Bearer <token>`, the shape GrpcBridge reads on the other side of the call.
//
// Both are borrowed for the duration of the call and neither is copied into the options.
struct GrpcCallOptions {
    std::uint32_t timeout_ms = 0;
    const PeerMetadata* metadata = nullptr;
    std::string_view auth_token;
    // The context this call continues, rendered as `traceparent`. Left null, the ambient
    // context of the calling thread is used -- which is what makes a hop inside a handler
    // carry the trace without every call site naming it.
    const trace::TraceParent* trace_parent = nullptr;
};

class GrpcClient {
public:
    explicit GrpcClient(http2::Client& client) : client_(client) {}

    GrpcClient(const GrpcClient&) = delete;
    GrpcClient& operator=(const GrpcClient&) = delete;

    // The two names, spelled the way gRPC does. A package name may contain dots, so only the
    // separator is special here: neither half may be empty and neither may contain a slash, and a
    // pair that is refused never reaches the wire.
    Expected<GrpcReply, GrpcFailure> call(std::string_view service, std::string_view method,
                                          BufferView request, GrpcCallOptions options = {}) {
        std::string path;
        if (!build_path(service, method, path)) {
            GrpcFailure failure;
            failure.code = ErrorCode::INVALID_ARGUMENT;
            return failure;
        }
        return call_path(path, request, options);
    }

    // The same call for a caller that already holds the path: a method derived from a descriptor,
    // a tool that passes it through from its own command line.
    Expected<GrpcReply, GrpcFailure> call_path(std::string_view path, BufferView request,
                                               GrpcCallOptions options = {}) {
        std::vector<http2::HeaderField> headers;
        if (options.metadata != nullptr) {
            headers.reserve(options.metadata->size() + 1);
            for (const auto& entry : options.metadata->entries()) {
                headers.push_back(http2::HeaderField{entry.first, entry.second});
            }
        }
        if (!options.auth_token.empty()) {
            headers.push_back(
                http2::HeaderField{"authorization", "Bearer " + std::string(options.auth_token)});
        }
        // A caller's own metadata is written first, so an explicit `traceparent` in it wins:
        // the injection below is what the call would carry if nobody said otherwise.
        const trace::TraceParent* parent =
            options.trace_parent != nullptr ? options.trace_parent : trace::current_parent();
        if (parent != nullptr) {
            trace::inject_traceparent(headers, *parent);
        }
        Expected<http2::CallResult> answered =
            client_.unary(path, request, options.timeout_ms, headers);
        if (!answered) {
            // No peer answered, so no status is invented: the transport error is the whole story
            // and the code is the one http2::Client already classified.
            GrpcFailure failure;
            failure.code = answered.error();
            return failure;
        }
        http2::CallResult& result = answered.value();
        if (result.status != http2::GrpcStatus::Ok) {
            // An answer, and a refusal: the peer decided this, so its status and its details are
            // kept as they arrived while the code is what this framework reads.
            GrpcFailure failure;
            failure.code = http2::error_from_grpc_status(result.status);
            failure.status = result.status;
            failure.status_message = std::move(result.status_message);
            failure.status_details = std::move(result.status_details);
            failure.trailers = std::move(result.trailers);
            return failure;
        }
        GrpcReply reply;
        reply.message = std::move(result.message);
        reply.status_details = std::move(result.status_details);
        reply.trailers = std::move(result.trailers);
        return reply;
    }

private:
    // The inverse of GrpcBridge's split_path, and refused the same way: the two names are what
    // the server keys on, so a path this function would not split back into them is a caller
    // mistake rather than something to send and let the far end guess at.
    static bool build_path(std::string_view service, std::string_view method, std::string& path) {
        if (service.empty() || method.empty() || service.find('/') != std::string_view::npos ||
            method.find('/') != std::string_view::npos) {
            return false;
        }
        path.clear();
        path.reserve(service.size() + method.size() + 2);
        path.push_back('/');
        path.append(service);
        path.push_back('/');
        path.append(method);
        return true;
    }

    http2::Client& client_;
};

}  // namespace tinyrpc::rpc

#endif  // TINYRPC_RPC_GRPC_CLIENT_HPP
