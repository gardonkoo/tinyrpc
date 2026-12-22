#ifndef TINYRPC_HTTP2_GRPC_REFLECTION_SERVICE_HPP
#define TINYRPC_HTTP2_GRPC_REFLECTION_SERVICE_HPP

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/grpc_reflection.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::http2 {

// How many services one answer may name. A reflection answer is a header-sized message read by a
// tool, and a service list past this is a directory listing rather than a catalogue.
inline constexpr std::size_t GRPC_REFLECTION_MAX_SERVICES = 512;

// `grpc.reflection.v1alpha.ServerReflection` (and `v1`), answered from what this endpoint can
// actually serve.
//
// The service list is what the route table implies -- `/pkg.Service/Method` means a service
// named `pkg.Service` -- plus whatever a deployment adds explicitly, which is how a gateway that
// installed one prefix route for a whole `RpcServer` reports the services that live behind it.
// Nothing is inferred about methods: a client that asks what a service's methods are is asking
// for its descriptor, and that is the file table, not a list of paths.
//
// One message per stream. grpcurl and grpc-go both open the reflection stream, send one
// `ServerReflectionRequest` and half-close, so answering the one message and ending the stream is
// the exchange they expect; a client that keeps the stream open for a second question gets the
// first answer and an end of stream, which is a shape it already has to handle.
class GrpcReflection {
public:
    explicit GrpcReflection(const Http2Server* server = nullptr) : server_(server) {}

    // Registers both protocol versions. The object has to outlive the endpoint, since the routes
    // hold it, and it remembers the endpoint so the service list it reports is the one the
    // endpoint currently answers.
    void attach(Http2Server& server) {
        server_ = &server;
        auto handler = [this](const GrpcRequest& request) { return handle(request); };
        server.route(std::string(GRPC_REFLECTION_V1ALPHA_PATH), handler);
        server.route(std::string(GRPC_REFLECTION_V1_PATH), std::move(handler));
    }

    // A service the route table cannot imply, such as one served by a prefix route.
    void add_service(std::string name) { explicit_.push_back(std::move(name)); }

    // The `host` a client sent, echoed in `valid_host`. Empty by default, which tells a client
    // this server is the one it asked rather than redirecting it anywhere.
    void set_valid_host(std::string host) { valid_host_ = std::move(host); }

    const Http2Server* server() const noexcept { return server_; }

    // Sorted and deduplicated: the route table's services and the explicit ones, in one order a
    // client can compare against a list it already has.
    std::vector<std::string> services() const {
        std::vector<std::string> names =
            server_ == nullptr ? std::vector<std::string>{} : server_->service_names();
        names.insert(names.end(), explicit_.begin(), explicit_.end());
        std::sort(names.begin(), names.end());
        names.erase(std::unique(names.begin(), names.end()), names.end());
        if (names.size() > GRPC_REFLECTION_MAX_SERVICES) {
            names.resize(GRPC_REFLECTION_MAX_SERVICES);
        }
        return names;
    }

    GrpcReply handle(const GrpcRequest& request) const {
        GrpcReply reply;
        const auto parsed = parse_reflection_request(BufferView(request.message));
        if (!parsed) {
            reply.status = GrpcStatus::InvalidArgument;
            reply.status_message = "a ServerReflectionRequest asks exactly one question";
            return reply;
        }
        ReflectionResponse response;
        response.valid_host = valid_host_;
        // The request as it arrived, echoed inside the answer: the protocol wants the reply to be
        // attributable to the question, and copying the bytes says that without re-encoding a
        // message this layer has already parsed.
        response.original_request = request.message;
        if (parsed.value().query == ReflectionQuery::ListServices) {
            response.kind = ReflectionResponse::Kind::ListServices;
            response.services = services();
        } else {
            response.kind = ReflectionResponse::Kind::Error;
            response.error_code = static_cast<int>(GrpcStatus::Unimplemented);
            response.error_message = "this endpoint answers list_services only";
        }
        const auto encoded = encode_reflection_response(response);
        if (!encoded) {
            // The answer did not fit the budget. An error answer is small and says why, which is
            // more use to a client than a call failed with no message.
            reply.status = GrpcStatus::Ok;
            ReflectionResponse failure;
            failure.valid_host = valid_host_;
            failure.original_request = request.message;
            failure.kind = ReflectionResponse::Kind::Error;
            failure.error_code = static_cast<int>(GrpcStatus::ResourceExhausted);
            failure.error_message = "the reflection answer does not fit this endpoint's budget";
            const auto fallback = encode_reflection_response(failure);
            if (!fallback) {
                reply.status = GrpcStatus::ResourceExhausted;
                reply.status_message = "reflection answer too large";
                return reply;
            }
            reply.message = fallback.value();
            return reply;
        }
        reply.message = encoded.value();
        return reply;
    }

private:
    const Http2Server* server_ = nullptr;
    std::vector<std::string> explicit_;
    std::string valid_host_;
};

}  // namespace tinyrpc::http2

#endif  // TINYRPC_HTTP2_GRPC_REFLECTION_SERVICE_HPP
