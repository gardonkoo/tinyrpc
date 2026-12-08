#ifndef TINYRPC_RPC_RPC_SERVER_HPP
#define TINYRPC_RPC_RPC_SERVER_HPP

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/metrics/registry.hpp"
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
// Two modes are supported:
//  - external reactor: the caller owns one EpollReactor, calls start() and then
//    runs reactor.run() on its own thread (used by the unit tests);
//  - own reactor pool: construct with a reactor count, call start() and then
//    start_background(), which binds the same port on every reactor through
//    SO_REUSEPORT and runs one reactor thread per endpoint. stop() shuts the
//    pool down and joins the threads.
//
// The service table is shared by every reactor: lookups take a shared lock and
// copy a shared_ptr, so a handler never runs under the registry lock and
// registration stays possible while the pool is serving traffic.
class RpcServer {
public:
    // Handler receives the method name and the decoded request payload and
    // returns the response payload. It runs on a reactor thread and must not
    // block for long.
    using Handler = std::function<Expected<Buffer>(std::string_view method, BufferView request)>;

    explicit RpcServer(EpollReactor& reactor,
                       ConnectionManager::Options options = ConnectionManager::Options{})
        : options_(options) {
        Endpoint endpoint;
        endpoint.reactor = &reactor;
        endpoint.manager = std::make_unique<ConnectionManager>(
            reactor,
            [this](Connection& connection, const codec::Frame& frame) {
                return handle_frame(connection, frame);
            },
            options_);
        endpoints_.push_back(std::move(endpoint));
    }

    // reactor_count listeners share one port through SO_REUSEPORT, one reactor
    // thread each. Kept below SERVER_MAX_ENDPOINT_COUNT.
    explicit RpcServer(std::size_t reactor_count,
                       ConnectionManager::Options options = ConnectionManager::Options{})
        : options_(options), owns_reactors_(true) {
        if (reactor_count == 0 || reactor_count > SERVER_MAX_ENDPOINT_COUNT) {
            failed_ = true;
            return;
        }
        if (reactor_count > 1) {
            options_.reuse_port = true;
        }
        endpoints_.reserve(reactor_count);
        for (std::size_t index = 0; index < reactor_count; ++index) {
            auto reactor = std::make_unique<EpollReactor>();
            if (!reactor->open().has_value()) {
                TINYRPC_LOG_ERROR("cannot open reactor %zu", index);
                failed_ = true;
                return;
            }
            Endpoint endpoint;
            endpoint.reactor = reactor.get();
            endpoint.owned = std::move(reactor);
            endpoint.manager = std::make_unique<ConnectionManager>(
                *endpoint.reactor,
                [this](Connection& connection, const codec::Frame& frame) {
                    return handle_frame(connection, frame);
                },
                options_);
            endpoints_.push_back(std::move(endpoint));
        }
    }

    ~RpcServer() { stop(); }

    RpcServer(const RpcServer&) = delete;
    RpcServer& operator=(const RpcServer&) = delete;

    Expected<void> register_service(std::string name, Handler handler) {
        if (name.empty() || name.size() > RPC_MAX_SERVICE_NAME_LENGTH || !handler) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        std::unique_lock<std::shared_mutex> lock(handlers_mutex_);
        if (handlers_.size() >= SERVER_MAX_SERVICE_COUNT) {
            TINYRPC_LOG_ERROR("service count exceeds %zu", SERVER_MAX_SERVICE_COUNT);
            return ErrorCode::LIMIT_EXCEEDED;
        }
        const auto inserted =
            handlers_.emplace(std::move(name), std::make_shared<Handler>(std::move(handler)));
        if (!inserted.second) {
            TINYRPC_LOG_WARN("service %s is already registered", inserted.first->first.c_str());
            return ErrorCode::ALREADY_EXISTS;
        }
        TINYRPC_LOG_INFO("registered service %s", inserted.first->first.c_str());
        return make_ok();
    }

    Expected<void> start(std::string_view ip, std::uint16_t port) {
        if (failed_ || endpoints_.empty()) {
            return ErrorCode::SOCKET_ERROR;
        }
        std::uint16_t bound = port;
        for (std::size_t index = 0; index < endpoints_.size(); ++index) {
            Endpoint& endpoint = endpoints_[index];
            // A multi reactor pool must share one port, so the first bind picks
            // the ephemeral port and the rest reuse it through SO_REUSEPORT.
            const Expected<void> started = endpoint.manager->start(ip, bound);
            if (!started) {
                TINYRPC_LOG_ERROR("reactor %zu failed to start on %s:%u", index,
                                  std::string(ip).c_str(), bound);
                return started.error();
            }
            if (bound == 0) {
                bound = endpoint.manager->port();
            }
        }
        port_ = bound;
        TINYRPC_LOG_INFO("rpc server ready: %zu reactor(s), %zu service(s), port %u",
                         endpoints_.size(), service_count(), port_);
        return make_ok();
    }

    // Spawns one thread per owned reactor. No-op in the external reactor mode,
    // where the caller drives reactor.run() itself.
    void start_background() {
        if (!owns_reactors_) {
            return;
        }
        for (Endpoint& endpoint : endpoints_) {
            if (endpoint.reactor == nullptr) {
                continue;
            }
            threads_.emplace_back([reactor = endpoint.reactor] { (void)reactor->run(); });
        }
    }

    void stop() {
        if (!owns_reactors_) {
            for (Endpoint& endpoint : endpoints_) {
                endpoint.manager->stop();
            }
            return;
        }
        for (Endpoint& endpoint : endpoints_) {
            if (endpoint.reactor != nullptr) {
                endpoint.reactor->stop();
            }
        }
        for (std::thread& thread : threads_) {
            if (thread.joinable()) {
                thread.join();
            }
        }
        threads_.clear();
        for (Endpoint& endpoint : endpoints_) {
            endpoint.manager->stop();
        }
    }

    // Stops accepting new work, waits up to `grace` for requests that are
    // already inside a handler to finish and write their response, then closes
    // the reactor pool. Requests that arrive while draining are answered with
    // OVERLOADED instead of being silently dropped. Idempotent.
    void shutdown(std::chrono::milliseconds grace) {
        if (shutdown_started_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        draining_.store(true, std::memory_order_release);
        const auto deadline = std::chrono::steady_clock::now() + grace;
        while (inflight_.load(std::memory_order_acquire) > 0 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const std::uint32_t remaining = inflight_.load(std::memory_order_acquire);
        if (remaining > 0) {
            TINYRPC_LOG_WARN("graceful shutdown timed out with %u request(s) in flight", remaining);
        } else {
            TINYRPC_LOG_INFO("graceful shutdown drained %zu reactor(s)", endpoints_.size());
        }
        if (owns_reactors_) {
            stop();
        } else {
            TINYRPC_LOG_INFO("reactor is owned by the caller; stop the loop and call stop()");
        }
    }

    bool draining() const noexcept { return draining_.load(std::memory_order_acquire); }

    std::uint32_t inflight_requests() const noexcept {
        return inflight_.load(std::memory_order_acquire);
    }

    std::uint16_t port() const noexcept { return port_; }

    std::size_t service_count() const noexcept {
        std::shared_lock<std::shared_mutex> lock(handlers_mutex_);
        return handlers_.size();
    }

    std::size_t reactor_count() const noexcept { return endpoints_.size(); }

    std::uint64_t request_count() const noexcept {
        return requests_.load(std::memory_order_relaxed);
    }

    std::uint64_t failure_count() const noexcept {
        return failures_.load(std::memory_order_relaxed);
    }

    // Optional Prometheus counters. Passing nullptr detaches the registry; the
    // internal atomics keep working either way.
    void set_metrics(metrics::Registry* registry) noexcept {
        metrics_.store(registry, std::memory_order_release);
    }

    // Publishes gauges that are cheap to read at scrape time. Called by the
    // HTTP admin server from its /metrics handler.
    void publish_metrics(metrics::Registry& registry) const {
        std::uint64_t live = 0;
        for (const Endpoint& endpoint : endpoints_) {
            live += endpoint.manager->connection_count();
        }
        (void)registry.set_gauge("tinyrpc_server_active_connections", "Live server connections",
                                 static_cast<double>(live));
        (void)registry.set_gauge("tinyrpc_server_reactors", "Reactor threads in the pool",
                                 static_cast<double>(endpoints_.size()));
        (void)registry.set_gauge("tinyrpc_server_services", "Registered services",
                                 static_cast<double>(service_count()));
    }

    // Only meaningful in the external reactor mode; the first endpoint manager.
    ConnectionManager* connections() noexcept {
        return endpoints_.empty() ? nullptr : endpoints_.front().manager.get();
    }

    // Per endpoint accepted connections, exposed so tests and metrics can see
    // that SO_REUSEPORT actually spreads peers across the pool.
    std::uint64_t accepted_count(std::size_t index) const noexcept {
        if (index >= endpoints_.size()) {
            return 0;
        }
        return endpoints_[index].manager->accepted_count();
    }

    std::uint64_t accepted_count() const noexcept {
        std::uint64_t total = 0;
        for (const Endpoint& endpoint : endpoints_) {
            total += endpoint.manager->accepted_count();
        }
        return total;
    }

private:
    void note_request() noexcept {
        requests_.fetch_add(1, std::memory_order_relaxed);
        if (metrics::Registry* registry = metrics_.load(std::memory_order_acquire)) {
            (void)registry->add_counter("tinyrpc_rpc_requests_total",
                                        "Unary RPC requests received");
        }
    }

    void note_failure() noexcept {
        failures_.fetch_add(1, std::memory_order_relaxed);
        if (metrics::Registry* registry = metrics_.load(std::memory_order_acquire)) {
            (void)registry->add_counter("tinyrpc_rpc_failures_total",
                                        "Unary RPC requests that failed");
        }
    }

    struct Endpoint {
        std::unique_ptr<EpollReactor> owned;
        EpollReactor* reactor = nullptr;
        std::unique_ptr<ConnectionManager> manager;
    };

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

    std::shared_ptr<Handler> find_handler(std::string_view service) const {
        std::shared_lock<std::shared_mutex> lock(handlers_mutex_);
        const auto iterator = handlers_.find(std::string(service));
        if (iterator == handlers_.end()) {
            return nullptr;
        }
        return iterator->second;
    }

    bool handle_frame(Connection& connection, const codec::Frame& frame) {
        if (frame.header.type != codec::MessageType::UNARY_REQUEST) {
            TINYRPC_LOG_WARN("connection id=%llu sent a non unary request frame", connection.id());
            note_failure();
            return false;
        }

        if (draining_.load(std::memory_order_acquire)) {
            codec::FrameHeader overloaded;
            overloaded.type = codec::MessageType::UNARY_RESPONSE;
            overloaded.status = codec::RpcStatus::OVERLOADED;
            overloaded.request_id = frame.header.request_id;
            const Buffer empty;
            (void)connection.send_frame(overloaded, frame.service_name, frame.method_name,
                                        empty.view());
            note_failure();
            return true;
        }

        inflight_.fetch_add(1, std::memory_order_acq_rel);
        note_request();
        codec::RpcStatus status = codec::RpcStatus::OK;
        Buffer response;

        const std::string service_name(frame.service_name.as_string_view());
        const std::string method_name(frame.method_name.as_string_view());
        const std::shared_ptr<Handler> handler = find_handler(service_name);
        if (handler == nullptr) {
            status = codec::RpcStatus::SERVICE_NOT_FOUND;
            note_failure();
            TINYRPC_LOG_WARN("request id=%llu references unknown service %s",
                             frame.header.request_id, service_name.c_str());
        } else {
            Expected<Buffer> handled = (*handler)(method_name, frame.payload);
            if (!handled) {
                status = status_for(handled.error());
                note_failure();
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
        inflight_.fetch_sub(1, std::memory_order_acq_rel);
        if (!sent) {
            TINYRPC_LOG_WARN("connection id=%llu response send failed: %s", connection.id(),
                             std::string(tinyrpc::to_string(sent.error())).c_str());
            return false;
        }
        return true;
    }

    ConnectionManager::Options options_;
    bool owns_reactors_ = false;
    bool failed_ = false;
    std::uint16_t port_ = 0;
    std::vector<Endpoint> endpoints_;
    std::vector<std::thread> threads_;

    mutable std::shared_mutex handlers_mutex_;
    std::unordered_map<std::string, std::shared_ptr<Handler>> handlers_;
    std::atomic<std::uint64_t> requests_{0};
    std::atomic<std::uint64_t> failures_{0};
    std::atomic<metrics::Registry*> metrics_{nullptr};
    std::atomic<bool> draining_{false};
    std::atomic<bool> shutdown_started_{false};
    std::atomic<std::uint32_t> inflight_{0};
};

}  // namespace tinyrpc::rpc

#endif  // TINYRPC_RPC_RPC_SERVER_HPP
