#ifndef TINYRPC_RPC_GRPC_BRIDGE_HPP
#define TINYRPC_RPC_GRPC_BRIDGE_HPP

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/rpc/peer_metadata.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/trace/context.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::rpc {

// gRPC over HTTP/2 as a door onto a service table that already exists.
//
// The mapping is the one gRPC defines and nothing else: `:path` is
// `/package.Service/Method`, so the leading slash and the last slash split it into the two
// names the server already keys on. The message bytes are handed to the handler exactly as
// they arrived -- a bridge that decoded and re-encoded would be a second implementation of
// the service's own codec, and the two would drift.
//
// `authorization: Bearer <token>` is mapped onto the metadata field the auth interceptor
// reads, so a gRPC caller meets the same credentials a native caller does. Every other
// regular field the protocol does not own -- a tracing id, a tenant, a request id -- is
// handed to the call as PeerMetadata, and whatever the call writes into its ReplyMetadata
// travels back in the reply's header block.
//
// What it deliberately does not do: asynchronous services. They answer through state a synchronous
// handler call cannot wait for (see RpcServer::invoke_unary), so a gRPC caller that reaches one is
// told UNIMPLEMENTED instead of being left on a call that will never produce an answer. Streaming
// methods are served -- `serve()` below -- and the shape of each one is declared when the route is
// registered on the endpoint, because the wire does not carry it.
class GrpcBridge {
public:
    explicit GrpcBridge(RpcServer& server) : server_(server) {}

    GrpcBridge(const GrpcBridge&) = delete;
    GrpcBridge& operator=(const GrpcBridge&) = delete;

    // One prefix route per endpoint, not one per service: the service name is in the path and
    // the table it is looked up in is live, so a service registered after this call is
    // reachable without re-attaching. The bridge has to outlive the endpoint, because the
    // route holds a reference to it.
    void attach(http2::Http2Server& endpoint) {
        endpoint.route_prefix("/",
                              [this](const http2::GrpcRequest& request) { return call(request); });
    }

    // One call, as the endpoint sees it. Public because a server that composes its own
    // routing -- a path that is not `/` -- should be able to reuse the mapping without
    // adopting the whole prefix.
    http2::GrpcReply call(const http2::GrpcRequest& request) const {
        http2::GrpcReply reply;
        std::string_view service;
        std::string_view method;
        if (!split_path(request.path, service, method)) {
            reply.status = http2::GrpcStatus::Unimplemented;
            reply.status_message = "a gRPC path is /package.Service/Method";
            return reply;
        }
        codec::FrameMetadata metadata;
        // The caller's other headers, which are not part of the RPC metadata block: they are
        // an HTTP/2 fact, they exist only for this transport, and a handler reads them through
        // the call context. PeerMetadata drops the fields the protocol owns, so the loop only
        // has to separate the two credential headers, which are consumed rather than passed on.
        PeerMetadata peer_headers;
        for (const http2::HeaderField& field : request.metadata) {
            // The tracing pair is consumed here rather than handed on: the ids it holds are
            // already the call's own after the extraction below, and a handler that wants to
            // continue the trace scopes the context it was given.
            if (trace::detail::equals_ignore_case(field.name, trace::TRACEPARENT_HEADER) ||
                trace::detail::equals_ignore_case(field.name, trace::TRACESTATE_HEADER)) {
                continue;
            }
            if (field.name != "authorization" && field.name != "x-tinyrpc-token") {
                peer_headers.add(field.name, field.value);
                continue;
            }
            std::string_view value = field.value;
            constexpr std::string_view BEARER_PREFIX = "Bearer ";
            if (value.size() > BEARER_PREFIX.size() &&
                equals_ignore_case(value.substr(0, BEARER_PREFIX.size()), BEARER_PREFIX)) {
                value.remove_prefix(BEARER_PREFIX.size());
            }
            // Cropped to the metadata budget rather than refused: a token longer than the
            // field exists to hold is a caller mistake the auth link will reject anyway, and
            // the alternative is a status this bridge cannot map to anything better.
            metadata.auth_token = std::string(value.substr(0, codec::RPC_METADATA_MAX_TOKEN_SIZE));
        }
        // The pair a caller of another implementation sends instead of the binary ids: the
        // trace and the span that made the call, which becomes the parent of the span this
        // endpoint is about to start.
        if (const auto parent = trace::extract_traceparent(request.metadata); parent.has_value()) {
            metadata.trace_id = parent->trace_id;
            metadata.span_id = parent->span_id;
        }
        // Where the call may leave headers of its own: a link or the handler writes one, and
        // the endpoint renders whatever survived into the reply's header block.
        ReplyMetadata reply_headers;
        const Expected<Buffer> answered =
            server_.invoke_unary(service, method, BufferView(request.message), std::move(metadata),
                                 CallHeaders{&peer_headers, &reply_headers});
        if (!answered) {
            reply.status = http2::grpc_status_from_error(answered.error());
            reply.status_message = std::string(to_string(answered.error()));
            return reply;
        }
        reply.message = answered.value().view().as_string_view();
        // Rendered after the answer so a call that failed carries no headers claiming what it
        // did. The endpoint validates each entry again before it reaches the wire; an entry
        // refused there is counted and dropped, not turned into a different status.
        for (const auto& entry : reply_headers.entries()) {
            reply.metadata.emplace_back(entry);
        }
        return reply;
    }

    // One streaming call, as the endpoint sees it. Which paths stream is not a fact the wire
    // carries -- gRPC states the method kind in the proto, not in the request -- so the
    // application registers the streaming paths on the endpoint, together with the shape each one
    // declares, and hands them here; what the stream means is then the service table's business,
    // exactly as it is for a unary path, and the shape has already been held to by the transport.
    //
    // The verdict is admission: when it fails the transport is still this function's, so the
    // failure is written back instead of being left for a handler that will never run.
    void serve(http2::GrpcStream stream) const {
        auto transport = std::make_shared<http2::GrpcStream>(std::move(stream));
        // From here the stream belongs to the service table: the handler runs on a worker and
        // ends it, so this endpoint's pool must not end it when this call returns.
        transport->adopt();
        std::string_view service;
        std::string_view method;
        if (!split_path(transport->path(), service, method)) {
            (void)transport->fail(ErrorCode::INVALID_ARGUMENT);
            return;
        }
        codec::FrameMetadata metadata;
        // The same credential mapping the unary path performs, for the same reason: a streaming
        // caller meets the same auth link. Other headers are the transport's own and are not
        // part of the RPC metadata block.
        for (const auto& field : transport->metadata()) {
            if (field.first != "authorization" && field.first != "x-tinyrpc-token") {
                continue;
            }
            std::string_view value = field.second;
            constexpr std::string_view BEARER_PREFIX = "Bearer ";
            if (value.size() > BEARER_PREFIX.size() &&
                equals_ignore_case(value.substr(0, BEARER_PREFIX.size()), BEARER_PREFIX)) {
                value.remove_prefix(BEARER_PREFIX.size());
            }
            metadata.auth_token = std::string(value.substr(0, codec::RPC_METADATA_MAX_TOKEN_SIZE));
        }
        // Same adoption as the unary path: a streaming caller's traceparent is the parent of
        // the span this stream starts.
        if (const auto parent = trace::extract_traceparent(transport->metadata());
            parent.has_value()) {
            metadata.trace_id = parent->trace_id;
            metadata.span_id = parent->span_id;
        }
        const Expected<void> admitted =
            server_.invoke_stream(service, method, transport, std::move(metadata));
        if (!admitted) {
            (void)transport->fail(admitted.error());
        }
    }

private:
    // `/package.Service/Method` into its two halves. The last slash is the boundary because a
    // package name may contain dots but a gRPC method name never contains a slash.
    static bool split_path(std::string_view path, std::string_view& service,
                           std::string_view& method) noexcept {
        if (path.size() < 3 || path.front() != '/') {
            return false;
        }
        path.remove_prefix(1);
        const std::size_t separator = path.rfind('/');
        if (separator == std::string_view::npos || separator == 0 || separator + 1 >= path.size()) {
            return false;
        }
        service = path.substr(0, separator);
        method = path.substr(separator + 1);
        return true;
    }

    static bool equals_ignore_case(std::string_view left, std::string_view right) noexcept {
        if (left.size() != right.size()) {
            return false;
        }
        for (std::size_t index = 0; index < left.size(); ++index) {
            auto a = static_cast<unsigned char>(left[index]);
            auto b = static_cast<unsigned char>(right[index]);
            if (a >= 'A' && a <= 'Z') {
                a = static_cast<unsigned char>(a - 'A' + 'a');
            }
            if (b >= 'A' && b <= 'Z') {
                b = static_cast<unsigned char>(b - 'A' + 'a');
            }
            if (a != b) {
                return false;
            }
        }
        return true;
    }

    RpcServer& server_;
};

}  // namespace tinyrpc::rpc

#endif  // TINYRPC_RPC_GRPC_BRIDGE_HPP