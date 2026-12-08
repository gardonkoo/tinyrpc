#ifndef TINYRPC_RPC_RPC_SERVER_HPP
#define TINYRPC_RPC_RPC_SERVER_HPP

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/connection.hpp"
#include "tinyrpc/net/connection_manager.hpp"
#include "tinyrpc/net/epoll_reactor.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::rpc {

// Unary RPC endpoint: accepts connections, decodes request frames, routes them
// to a registered service handler and writes the response frame back with the
// same request id.
//
// The server is single threaded like the reactor: register_service() and
// start() must run on the reactor thread, handlers run there too, and the
// counters are atomic so they can be scraped from another thread.
class RpcServer {
public:
    // Handler receives the method name and the decoded request payload and
    // returns the response payload. It runs on the reactor thread and must not
    // block for long.
    using Handler = std::function<Expected<Buffer>(std::string_view method, BufferView request)>;

    explicit RpcServer(EpollReactor& reactor,
                       ConnectionManager::Options options = ConnectionManager::Options{})
        : manager_(
              reactor,
              [this](Connection& connection, const codec::Frame& frame) {
                  return handle_frame(connection, frame);
              },
              options) {}

    RpcServer(const RpcServer&) = delete;
    RpcServer& operator=(const RpcServer&) = delete;

    Expected<void> register_service(std::string name, Handler handler) {
        if (name.empty() || name.size() > RPC_MAX_SERVICE_NAME_LENGTH || !handler) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (handlers_.size() >= SERVER_MAX_SERVICE_COUNT) {
            TINYRPC_LOG_ERROR("service count exceeds %zu", SERVER_MAX_SERVICE_COUNT);
            return ErrorCode::LIMIT_EXCEEDED;
        }
        const auto inserted = handlers_.emplace(std::move(name), std::move(handler));
        if (!inserted.second) {
            TINYRPC_LOG_WARN("service %s is already registered", inserted.first->first.c_str());
            return ErrorCode::ALREADY_EXISTS;
        }
        TINYRPC_LOG_INFO("registered service %s", inserted.first->first.c_str());
        return make_ok();
    }

    Expected<void> start(std::string_view ip, std::uint16_t port) {
        const Expected<void> started = manager_.start(ip, port);
        if (!started) {
            return started;
        }
        TINYRPC_LOG_INFO("rpc server ready with %zu services on port %u", handlers_.size(),
                         manager_.port());
        return make_ok();
    }

    void stop() { manager_.stop(); }

    std::uint16_t port() const noexcept { return manager_.port(); }

    std::size_t service_count() const noexcept { return handlers_.size(); }

    std::uint64_t request_count() const noexcept {
        return requests_.load(std::memory_order_relaxed);
    }

    std::uint64_t failure_count() const noexcept {
        return failures_.load(std::memory_order_relaxed);
    }

    ConnectionManager& connections() noexcept { return manager_; }

private:
    static codec::RpcStatus status_for(ErrorCode error) noexcept {
        switch (error) {
            case ErrorCode::SERVICE_NOT_FOUND:
                return codec::RpcStatus::SERVICE_NOT_FOUND;
            case ErrorCode::METHOD_NOT_FOUND:
                return codec::RpcStatus::METHOD_NOT_FOUND;
            case ErrorCode::DEADLINE_EXCEEDED:
                return codec::RpcStatus::DEADLINE_EXCEEDED;
            case ErrorCode::OVERLOADED:
            case ErrorCode::RESOURCE_EXHAUSTED:
                return codec::RpcStatus::OVERLOADED;
            case ErrorCode::RPC_CANCELLED:
                return codec::RpcStatus::CANCELLED;
            case ErrorCode::INVALID_ARGUMENT:
            case ErrorCode::MALFORMED_FRAME:
            case ErrorCode::LIMIT_EXCEEDED:
                return codec::RpcStatus::INVALID_REQUEST;
            case ErrorCode::NOT_SUPPORTED:
            case ErrorCode::UNSUPPORTED_FRAME_TYPE:
            case ErrorCode::UNSUPPORTED_VERSION:
                return codec::RpcStatus::NOT_SUPPORTED;
            default:
                return codec::RpcStatus::INTERNAL_ERROR;
        }
    }

    bool handle_frame(Connection& connection, const codec::Frame& frame) {
        if (frame.header.type != codec::MessageType::UNARY_REQUEST) {
            TINYRPC_LOG_WARN("connection id=%llu sent a non unary request frame", connection.id());
            failures_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        requests_.fetch_add(1, std::memory_order_relaxed);
        codec::RpcStatus status = codec::RpcStatus::OK;
        Buffer response;

        const std::string service_name(frame.service_name.as_string_view());
        const std::string method_name(frame.method_name.as_string_view());
        const auto iterator = handlers_.find(service_name);
        if (iterator == handlers_.end()) {
            status = codec::RpcStatus::SERVICE_NOT_FOUND;
            failures_.fetch_add(1, std::memory_order_relaxed);
            TINYRPC_LOG_WARN("request id=%llu references unknown service %s",
                             frame.header.request_id, service_name.c_str());
        } else {
            Expected<Buffer> handled = iterator->second(method_name, frame.payload);
            if (!handled) {
                status = status_for(handled.error());
                failures_.fetch_add(1, std::memory_order_relaxed);
                TINYRPC_LOG_WARN("request id=%llu %s.%s failed: %s", frame.header.request_id,
                                 service_name.c_str(), method_name.c_str(),
                                 std::string(tinyrpc::to_string(handled.error())).c_str());
            } else {
                response = std::move(handled.value());
                TINYRPC_LOG_DEBUG("request id=%llu %s.%s served (%zu bytes)",
                                  frame.header.request_id, service_name.c_str(),
                                  method_name.c_str(), response.size());
            }
        }

        codec::FrameHeader header;
        header.type = codec::MessageType::UNARY_RESPONSE;
        header.status = status;
        header.request_id = frame.header.request_id;

        const Expected<void> sent =
            connection.send_frame(header, frame.service_name, frame.method_name, response.view());
        if (!sent) {
            TINYRPC_LOG_WARN("connection id=%llu response send failed: %s", connection.id(),
                             std::string(tinyrpc::to_string(sent.error())).c_str());
            return false;
        }
        return true;
    }

    ConnectionManager manager_;
    std::unordered_map<std::string, Handler> handlers_;
    std::atomic<std::uint64_t> requests_{0};
    std::atomic<std::uint64_t> failures_{0};
};

}  // namespace tinyrpc::rpc

#endif  // TINYRPC_RPC_RPC_SERVER_HPP
