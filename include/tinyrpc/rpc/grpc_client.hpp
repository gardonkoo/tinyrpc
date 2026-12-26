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

class GrpcClient;

// One call in progress, for a caller whose request or answer is more than one message.
//
// The verbs are the ones gRPC names: send a message, finish the request, receive the answer,
// cancel. A unary call is those four with one message on each side, which is why there is no second
// path through this file for it.
//
// A GrpcStream is a claim on one connection, not a connection of its own: it must not outlive the
// GrpcClient it came from, and the single driver rule applies to it exactly as it does to
// http2::Client -- one thread per connection, so one thread per stream, and two streams of the same
// connection driven from two threads are a data race.
//
// Every verb that can fail returns a GrpcFailure rather than throwing, and a failure here is final:
// the stream is done with, and the next verb on it is a local error.
class GrpcStream {
public:
    GrpcStream(GrpcStream&& other) noexcept = default;
    // client_ and handle_ are claims on the connection, not values: a moved-to stream would have
    // to rebind the reference, so only construction moves and assignment stays deleted.
    GrpcStream& operator=(GrpcStream&& other) noexcept = delete;
    GrpcStream(const GrpcStream&) = delete;
    GrpcStream& operator=(const GrpcStream&) = delete;

    // The stream id the peer knows this stream by. For a log line, and for pairing a reset with the
    // call it killed.
    std::uint32_t id() const noexcept { return handle_.id(); }

    explicit operator bool() const noexcept { return static_cast<bool>(handle_); }

    // One request message. The caller writes the payload; the prefix and the coding are this
    // client's. A message over the connection's ceiling is refused here, before the wire sees it.
    std::optional<GrpcFailure> send(BufferView message) {
        if (!handle_) {
            return local_failure(ErrorCode::INVALID_ARGUMENT);
        }
        const Expected<std::string> framed = client_.encode_request_message(message);
        if (!framed) {
            return local_failure(framed.error());
        }
        const Expected<void> sent = handle_.send(BufferView(framed.value()));
        if (!sent) {
            return local_failure(sent.error());
        }
        return std::nullopt;
    }

    // Ends the request. Trailers, when the caller has any, are the last thing the peer reads from
    // this side. A `finish` with nothing sent first is a request with an empty body, which is
    // legal; a second `finish` is a local error.
    std::optional<GrpcFailure> finish(
        const std::vector<std::pair<std::string, std::string>>& trailers = {}) {
        if (!handle_) {
            return local_failure(ErrorCode::INVALID_ARGUMENT);
        }
        std::vector<http2::HeaderField> fields;
        fields.reserve(trailers.size());
        for (const auto& entry : trailers) {
            fields.push_back(http2::HeaderField{entry.first, entry.second});
        }
        const Expected<void> ended = handle_.finish(fields);
        if (!ended) {
            return local_failure(ended.error());
        }
        return std::nullopt;
    }

    // Waits for the answer and decodes it. One message comes back, which is what a gRPC stream's
    // answer is here: the framing, the coding and the status are the parts a caller should not have
    // to reassemble, and a server that answers with more than one message is a gap this verb names
    // rather than a shape it half reads.
    Expected<GrpcReply, GrpcFailure> recv();

    // Tells the peer to stop, and drops any answer already on its way. Nothing is read afterwards.
    // The reset is queued on the connection rather than written here, and a connection that is
    // already gone has nothing left to be told: there is no outcome for a caller to act on.
    void cancel() { (void)handle_.cancel(); }

private:
    friend class GrpcClient;

    GrpcStream(http2::Client& client, http2::Client::StreamHandle handle)
        : client_(client), handle_(std::move(handle)) {}

    static GrpcFailure local_failure(ErrorCode code) {
        GrpcFailure failure;
        failure.code = code;
        return failure;
    }

    http2::Client& client_;
    http2::Client::StreamHandle handle_;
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
        // Refused before a stream is opened: a message this connection will not send is not a
        // reason to put a head on the wire and then reset the stream behind it.
        if (request.size() > client_.max_message_size()) {
            GrpcFailure failure;
            failure.code = ErrorCode::LIMIT_EXCEEDED;
            return failure;
        }
        Expected<GrpcStream, GrpcFailure> started = start(path, options);
        if (!started) {
            return std::move(started).error();
        }
        GrpcStream stream = std::move(started.value());
        std::optional<GrpcFailure> failed = stream.send(request);
        if (failed.has_value()) {
            stream.cancel();
            return std::move(*failed);
        }
        failed = stream.finish();
        if (failed.has_value()) {
            stream.cancel();
            return std::move(*failed);
        }
        return stream.recv();
    }

    // Opens one call on this connection and hands it back, so a caller with a body it builds in
    // pieces sends them itself. The stream is opened here, not on the first `send`: a refusal the
    // connection can answer -- a ceiling the peer set, a head too large for its frame size -- comes
    // back from this verb rather than from the middle of a body.
    Expected<GrpcStream, GrpcFailure> start(std::string_view path, GrpcCallOptions options = {}) {
        Expected<http2::Client::StreamHandle> opened =
            client_.open_stream(path, call_headers(options), options.timeout_ms);
        if (!opened) {
            // No peer answered, so no status is invented: the transport error is the whole story
            // and the code is the one http2::Client already classified.
            GrpcFailure failure;
            failure.code = opened.error();
            return failure;
        }
        return GrpcStream(client_, std::move(opened.value()));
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

    // What a call carries besides its message: the caller's metadata, then its own headers in the
    // order a peer should read them.
    static std::vector<http2::HeaderField> call_headers(const GrpcCallOptions& options) {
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
        return headers;
    }

    // An answer, or the failure that stands for it. Shared with GrpcStream, so a unary call and a
    // streamed one report the same peer in the same words.
    static Expected<GrpcReply, GrpcFailure> to_reply(Expected<http2::CallResult> answered) {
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

    // GrpcStream reads the answer through to_reply, which is this class's reading of a peer and not
    // a second copy of it elsewhere.
    friend class GrpcStream;

    http2::Client& client_;
};

// Defined here because it reaches GrpcClient's reading of a peer, and that class is complete only
// past this point.
inline Expected<GrpcReply, GrpcFailure> GrpcStream::recv() {
    return GrpcClient::to_reply(handle_.recv());
}

}  // namespace tinyrpc::rpc

#endif  // TINYRPC_RPC_GRPC_CLIENT_HPP
