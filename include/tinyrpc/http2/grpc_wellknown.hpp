#ifndef TINYRPC_HTTP2_GRPC_WELLKNOWN_HPP
#define TINYRPC_HTTP2_GRPC_WELLKNOWN_HPP

#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::http2 {

// The two services every gRPC client asks for before it asks for anything else.
//
// `grpc.health.v1.Health` is answerable today: `Check` is a unary call, so it is a route like
// any other and this file is a small state holder in front of it. `Watch` is server streaming
// and `grpc.reflection.v1(alpha).ServerReflection` is bidirectional streaming, so neither can be
// served until #121 lands the stream-shaped handler -- and reflection additionally needs the
// descriptor sets #120 is about.
//
// The three stream-shaped methods are registered rather than left to the endpoint's unknown-route
// answer. Timing is the same either way -- this endpoint has no stream-shaped handler, so it
// reads the request message before it answers, which is also what grpcurl and grpc-go send before
// they wait -- but the sentence is not: "reflection needs streaming (#121)" tells a caller what
// the gap is, and "no handler for /grpc.reflection..." tells it the server has never heard of the
// service. Answering a stream at HEADERS time, before any message, belongs to #121 with the
// handler shape that would then have something to stream.

// `grpc.health.v1.HealthCheckResponse.ServingStatus`, in the order the protocol numbers them.
enum class HealthStatus : int {
    Unknown = 0,
    Serving = 1,
    NotServing = 2,
    ServiceUnknown = 3,
};

inline constexpr std::string_view GRPC_HEALTH_SERVICE = "grpc.health.v1.Health";
inline constexpr std::string_view GRPC_HEALTH_CHECK_PATH = "/grpc.health.v1.Health/Check";
inline constexpr std::string_view GRPC_HEALTH_WATCH_PATH = "/grpc.health.v1.Health/Watch";
inline constexpr std::string_view GRPC_REFLECTION_V1ALPHA_PATH =
    "/grpc.reflection.v1alpha.ServerReflection/ServerReflectionInfo";
inline constexpr std::string_view GRPC_REFLECTION_V1_PATH =
    "/grpc.reflection.v1.ServerReflection/ServerReflectionInfo";

// How many services one `GrpcHealth` may track, and how long a name may be. A health table is
// written by the deployment, not by a peer, so this is a guard against a typo loop rather than
// an attack surface -- but an unbounded map reached from a string a caller chose is the kind of
// thing that becomes one.
inline constexpr std::size_t GRPC_HEALTH_MAX_SERVICES = 64;
inline constexpr std::size_t GRPC_HEALTH_MAX_SERVICE_NAME = 128;

// `grpc.health.v1.HealthCheckRequest`: one optional `service` (field 1). The protobuf wire form
// is short enough to read and write without a runtime, which is the same bargain `google.rpc.
// Status` gets in `http2/grpc.hpp`.
//
// A request with an unknown field is refused rather than tolerated: this message has exactly one
// field, so bytes that are not it are a request this endpoint did not understand, and answering
// "SERVING" to a request it did not understand is worse than saying so.
inline Expected<std::string> parse_health_check_request(BufferView bytes) {
    std::string service;
    std::size_t offset = 0;
    const std::string_view body = bytes.as_string_view();
    while (offset < body.size()) {
        const auto key = read_protobuf_varint(body, offset);
        if (!key) {
            return key.error();
        }
        if ((key.value() >> 3U) != 1U || (key.value() & 0x07U) != 2U) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        const auto length = read_protobuf_varint(body, offset);
        if (!length) {
            return length.error();
        }
        if (length.value() > body.size() - offset) {
            return ErrorCode::TRUNCATED;
        }
        if (length.value() > GRPC_HEALTH_MAX_SERVICE_NAME) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        service.assign(body.substr(offset, length.value()));
        offset += static_cast<std::size_t>(length.value());
    }
    return service;
}

// `grpc.health.v1.HealthCheckResponse`: one enum field. A default value writes no field at all,
// as every protobuf encoder does, so `Unknown` is the empty message.
inline std::string encode_health_check_response(HealthStatus status) {
    std::string out;
    if (status == HealthStatus::Unknown) {
        return out;
    }
    out.push_back('\x08');
    append_protobuf_varint(out, static_cast<std::uint64_t>(status));
    return out;
}

inline Expected<HealthStatus> parse_health_check_response(BufferView bytes) {
    const std::string_view body = bytes.as_string_view();
    HealthStatus status = HealthStatus::Unknown;
    std::size_t offset = 0;
    while (offset < body.size()) {
        const auto key = read_protobuf_varint(body, offset);
        if (!key) {
            return key.error();
        }
        if ((key.value() >> 3U) != 1U || (key.value() & 0x07U) != 0U) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        const auto value = read_protobuf_varint(body, offset);
        if (!value) {
            return value.error();
        }
        switch (value.value()) {
            case 0:
                status = HealthStatus::Unknown;
                break;
            case 1:
                status = HealthStatus::Serving;
                break;
            case 2:
                status = HealthStatus::NotServing;
                break;
            case 3:
                status = HealthStatus::ServiceUnknown;
                break;
            default:
                return ErrorCode::INVALID_ARGUMENT;
        }
    }
    return status;
}

inline std::string_view health_status_name(HealthStatus status) noexcept {
    switch (status) {
        case HealthStatus::Serving:
            return "SERVING";
        case HealthStatus::NotServing:
            return "NOT_SERVING";
        case HealthStatus::ServiceUnknown:
            return "SERVICE_UNKNOWN";
        case HealthStatus::Unknown:
            break;
    }
    return "UNKNOWN";
}

// A health table with the protocol in front of it. Two statuses exist because the two questions
// are different: the empty name is the server's own health, a name is one service's.
//
// An unset name answers `NOT_FOUND`, which is what the protocol asks for and what a load
// balancer reads as "do not send me here". An unset empty name answers `SERVING`, and that is a
// claim this object can actually keep: it is only reachable while the endpoint is up and
// answering, which is all "the server is healthy" means from the outside. A deployment whose
// readiness depends on a database sets the empty name itself and gets that answer instead. A
// drain flips the empty name to `NOT_SERVING` by itself, because that is a fact the endpoint
// knows and the deployment does not have to watch for.
//
// The table is shared: `Check` runs on whichever reactor thread carried the stream, and the
// deployment sets and clears entries from its own threads (a readiness probe that just lost its
// database does not wait for a reactor). The drain observer is the third writer, and it runs on
// the reactor thread that posted the drain. Every read and every write therefore takes `mutex_`,
// and the capacity check sits inside the same critical section as the insert it guards.
class GrpcHealth {
public:
    // `""` is the whole server. Returns false -- and changes nothing -- when the name is too
    // long or the table is full, rather than truncating a name into a different service or
    // evicting one the deployment still reports on.
    bool set_status(std::string service, HealthStatus status) {
        if (service.size() > GRPC_HEALTH_MAX_SERVICE_NAME) {
            return false;
        }
        const std::lock_guard<std::mutex> guard(mutex_);
        if (statuses_.find(service) == statuses_.end() &&
            statuses_.size() >= GRPC_HEALTH_MAX_SERVICES) {
            return false;
        }
        statuses_.insert_or_assign(std::move(service), status);
        return true;
    }

    bool erase(std::string_view service) {
        const std::lock_guard<std::mutex> guard(mutex_);
        return statuses_.erase(std::string(service)) != 0;
    }

    // The stored answer, or what an absent entry means: `Serving` for the server itself,
    // `ServiceUnknown` for a service nobody registered.
    HealthStatus status(std::string_view service) const {
        const std::lock_guard<std::mutex> guard(mutex_);
        const auto found = statuses_.find(service);
        if (found != statuses_.end()) {
            return found->second;
        }
        return service.empty() ? HealthStatus::Serving : HealthStatus::ServiceUnknown;
    }

    std::size_t size() const {
        const std::lock_guard<std::mutex> guard(mutex_);
        return statuses_.size();
    }

    // Both routes of the service: `Check` answers from the table, `Watch` says what it is
    // waiting for. The health object has to outlive the endpoint, since the routes hold it.
    void attach(Http2Server& server) {
        server.route(std::string(GRPC_HEALTH_CHECK_PATH),
                     [this](const GrpcRequest& request) { return check(request); });
        server.route(std::string(GRPC_HEALTH_WATCH_PATH), [](const GrpcRequest&) {
            GrpcReply reply;
            reply.status = GrpcStatus::Unimplemented;
            reply.status_message = "Health/Watch needs server streaming (#121)";
            return reply;
        });
        // A drain is the one fact this table learns without being told: the endpoint is still
        // answering calls in flight and will take no new ones. Flipping the whole-service answer
        // on the reactor thread, before the listener goes, gives a load balancer somewhere else
        // to send the next request; announcing GOAWAY first would have it retry here. The write
        // bypasses the budget on purpose -- "" always fits, and a drain that silently failed to
        // say NOT_SERVING because the table happened to be full would be worse than the entry.
        server.add_drain_observer([this] {
            const std::lock_guard<std::mutex> guard(mutex_);
            statuses_.insert_or_assign(std::string(), HealthStatus::NotServing);
        });
    }

    GrpcReply check(const GrpcRequest& request) const {
        GrpcReply reply;
        const auto service = parse_health_check_request(BufferView(request.message));
        if (!service) {
            reply.status = GrpcStatus::InvalidArgument;
            reply.status_message = "a HealthCheckRequest is one service name";
            return reply;
        }
        const HealthStatus answer = status(service.value());
        if (answer == HealthStatus::ServiceUnknown) {
            reply.status = GrpcStatus::NotFound;
            reply.status_message = "unknown service " + service.value();
            return reply;
        }
        reply.message = encode_health_check_response(answer);
        return reply;
    }

private:
    mutable std::mutex mutex_;
    std::map<std::string, HealthStatus, std::less<>> statuses_;
};

// Registers both reflection versions against `UNIMPLEMENTED`, with a message that says why. Left
// as unknown paths the endpoint answers the same status, but with "no handler for ..." -- which
// reads as a server that has never heard of reflection rather than one that knows exactly what it
// is missing. A client that reads the reason can decide to retry with a descriptor set.
inline void refuse_reflection(Http2Server& server) {
    auto refusal = [](const GrpcRequest&) {
        GrpcReply reply;
        reply.status = GrpcStatus::Unimplemented;
        reply.status_message = "reflection needs streaming (#121) and descriptor sets (#120)";
        return reply;
    };
    server.route(std::string(GRPC_REFLECTION_V1ALPHA_PATH), refusal);
    server.route(std::string(GRPC_REFLECTION_V1_PATH), std::move(refusal));
}

}  // namespace tinyrpc::http2

#endif  // TINYRPC_HTTP2_GRPC_WELLKNOWN_HPP
