#ifndef TINYRPC_RPC_RPC_SERVER_HPP
#define TINYRPC_RPC_RPC_SERVER_HPP

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/accept_dispatcher.hpp"
#include "tinyrpc/net/connection.hpp"
#include "tinyrpc/net/connection_manager.hpp"
#include "tinyrpc/net/epoll_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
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
//    start_background(). One listener accepts on the first reactor and hands
//    each new connection to the next reactor in round-robin order, so the load
//    stays even without relying on the SO_REUSEPORT hash. stop() shuts the pool
//    down and joins the threads.
//
// The service table is shared by every reactor: lookups take a shared lock and
// copy a shared_ptr, so a handler never runs under the registry lock and
// registration stays possible while the pool is serving traffic.
class RpcServer {
public:
    using Clock = std::chrono::steady_clock;

    // Handler receives the method name and the decoded request payload and
    // returns the response payload. It runs on a reactor thread and must not
    // block for long.
    using Handler = std::function<Expected<Buffer>(std::string_view method, BufferView request)>;

    explicit RpcServer(EpollReactor& reactor,
                       ConnectionManager::Options options = ConnectionManager::Options{})
        : options_(options) {
        Endpoint endpoint;
        endpoint.reactor = &reactor;
        endpoint.counters = std::make_unique<EndpointCounters>();
        EndpointCounters* counters = endpoint.counters.get();
        endpoint.manager = std::make_shared<ConnectionManager>(
            reactor,
            [this, counters](Connection& connection, const codec::Frame& frame) {
                return handle_frame(connection, frame, *counters);
            },
            options_);
        endpoints_.push_back(std::move(endpoint));
    }

    // One reactor thread per endpoint; a single listener dispatches accepted
    // connections round-robin across them. Kept below SERVER_MAX_ENDPOINT_COUNT.
    explicit RpcServer(std::size_t reactor_count,
                       ConnectionManager::Options options = ConnectionManager::Options{})
        : options_(options), owns_reactors_(true) {
        if (reactor_count == 0 || reactor_count > SERVER_MAX_ENDPOINT_COUNT) {
            failed_ = true;
            return;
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
            endpoint.counters = std::make_unique<EndpointCounters>();
            EndpointCounters* counters = endpoint.counters.get();
            endpoint.manager = std::make_shared<ConnectionManager>(
                *endpoint.reactor,
                [this, counters](Connection& connection, const codec::Frame& frame) {
                    return handle_frame(connection, frame, *counters);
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
        std::lock_guard<std::mutex> lock(handlers_mutex_);
        const ServiceTable* current = handlers_ptr_.load(std::memory_order_relaxed);
        if (current != nullptr) {
            if (current->size() >= SERVER_MAX_SERVICE_COUNT) {
                TINYRPC_LOG_ERROR("service count exceeds %zu", SERVER_MAX_SERVICE_COUNT);
                return ErrorCode::LIMIT_EXCEEDED;
            }
            for (const ServiceEntry& entry : *current) {
                if (entry.name == name) {
                    TINYRPC_LOG_WARN("service %s is already registered", entry.name.c_str());
                    return ErrorCode::ALREADY_EXISTS;
                }
            }
        }
        // Publish a new immutable table. Readers never take a lock: they load
        // the pointer and scan the (tiny) vector. Retired tables are kept
        // alive until destruction so a reader that raced the swap stays valid.
        auto next = std::make_shared<ServiceTable>();
        if (current != nullptr) {
            *next = *current;
            retired_.push_back(handlers_owner_);
        }
        next->push_back(ServiceEntry{name, std::make_shared<Handler>(std::move(handler))});
        TINYRPC_LOG_INFO("registered service %s", name.c_str());
        handlers_owner_ = std::move(next);
        handlers_ptr_.store(handlers_owner_.get(), std::memory_order_release);
        return make_ok();
    }

    Expected<void> start(std::string_view ip, std::uint16_t port) {
        if (failed_ || endpoints_.empty()) {
            return ErrorCode::SOCKET_ERROR;
        }
        if (endpoints_.size() == 1) {
            const Expected<void> started = endpoints_[0].manager->start(ip, port);
            if (!started) {
                TINYRPC_LOG_ERROR("reactor 0 failed to start on %s:%u", std::string(ip).c_str(),
                                  port);
                return started.error();
            }
            port_ = endpoints_[0].manager->port();
            set_endpoint_labels(ip, port_);
            TINYRPC_LOG_INFO("rpc server ready: 1 reactor(s), %zu service(s), port %u",
                             service_count(), port_);
            return make_ok();
        }

        // One listener owned by the server, dispatched round-robin to the
        // reactors. A single listener avoids the SO_REUSEPORT hash, which on
        // loopback can pile several connections onto one reactor.
        auto listener = create_tcp_listener(ip, port, SERVER_LISTEN_BACKLOG, false);
        if (!listener.has_value()) {
            TINYRPC_LOG_ERROR("failed to create the shared listener on %s:%u",
                              std::string(ip).c_str(), port);
            return listener.error();
        }
        const Expected<std::uint16_t> bound = bound_port(listener->get());
        if (!bound.has_value()) {
            return bound.error();
        }
        port_ = bound.value();
        set_endpoint_labels(ip, port_);
        std::size_t started_endpoints = 0;
        for (std::size_t index = 0; index < endpoints_.size(); ++index) {
            const Expected<void> started = endpoints_[index].manager->start_shared(port_);
            if (!started) {
                TINYRPC_LOG_ERROR("reactor %zu failed to start on port %u", index, port_);
                // Leave the pool in the state it had before start(): timers of
                // the reactors that did start are torn down, the port is
                // cleared, and the caller can retry or destroy the server.
                rollback_start(started_endpoints);
                return started.error();
            }
            ++started_endpoints;
        }

        accept_dispatcher_ = net::AcceptDispatcher(endpoints_.size());
        acceptor_ = std::make_unique<tinyrpc::detail::AcceptHandler>(
            *endpoints_[0].reactor, std::move(*listener), [this] { return accept_round_robin(); });
        const Expected<void> added = endpoints_[0].reactor->add(
            acceptor_->fd(), acceptor_.get(), EpollReactor::READ_EVENTS | EPOLLET);
        if (!added.has_value()) {
            acceptor_.reset();
            rollback_start(started_endpoints);
            return added.error();
        }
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
            acceptor_.reset();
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
        // The reactor threads are gone, so it is safe to unregister and close
        // the shared listener from here.
        acceptor_.reset();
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
        while (total_inflight() > 0 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const std::uint32_t remaining = total_inflight();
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

    std::uint32_t inflight_requests() const noexcept { return total_inflight(); }

    std::uint16_t port() const noexcept { return port_; }

    std::size_t service_count() const noexcept {
        const ServiceTable* table = handlers_ptr_.load(std::memory_order_acquire);
        return table == nullptr ? 0 : table->size();
    }

    std::size_t reactor_count() const noexcept { return endpoints_.size(); }

    std::uint64_t request_count() const noexcept {
        std::uint64_t total = 0;
        for (const Endpoint& endpoint : endpoints_) {
            if (endpoint.counters != nullptr) {
                total += endpoint.counters->requests.load(std::memory_order_relaxed);
            }
        }
        return total;
    }

    std::uint64_t failure_count() const noexcept {
        std::uint64_t total = 0;
        for (const Endpoint& endpoint : endpoints_) {
            if (endpoint.counters != nullptr) {
                total += endpoint.counters->failures.load(std::memory_order_relaxed);
            }
        }
        return total;
    }

    // Optional Prometheus counters. Passing nullptr detaches the registry; the
    // internal atomics keep working either way. The registry must outlive the
    // server, or be detached before it is destroyed: each reactor caches the
    // series handles it resolved and hands them back when the pointer changes.
    void set_metrics(metrics::Registry* registry) noexcept {
        metrics_.store(registry, std::memory_order_release);
    }

    // Publishes gauges that are cheap to read at scrape time. Called by the
    // HTTP admin server from its /metrics handler.
    void publish_metrics(metrics::Registry& registry) const {
        std::uint64_t live = 0;
        for (const Endpoint& endpoint : endpoints_) {
            const std::uint64_t endpoint_live = endpoint.manager->connection_count();
            live += endpoint_live;
            if (endpoint.counters->endpoint.empty()) {
                continue;
            }
            // Per endpoint gauge so a scrape can tell an uneven dispatcher from
            // an evenly loaded pool; the process wide sum stays available below.
            (void)registry.set_gauge("tinyrpc_server_endpoint_active_connections",
                                     "Live server connections per listening endpoint",
                                     {{"endpoint", endpoint.counters->endpoint}},
                                     static_cast<double>(endpoint_live));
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
    // that the round-robin dispatcher spreads peers across the pool.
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
    using MetricSeries = metrics::Registry::Series;

    // Per (service, method) handles, resolved on first use on this endpoint's
    // reactor thread.
    struct MethodHandles {
        std::string service;
        std::string method;
        MetricSeries* requests = nullptr;
        MetricSeries* latency = nullptr;
    };

    // Resolved metric handles for one endpoint. A handle is owned by the registry
    // and stays valid until the registry dies, so the cache is only reused while
    // the registry it was resolved against is still the attached one.
    struct MetricHandles {
        metrics::Registry* registry = nullptr;
        MetricSeries* requests = nullptr;
        MetricSeries* failures = nullptr;
        MetricSeries* latency = nullptr;
        std::array<MetricSeries*, static_cast<std::size_t>(codec::RpcStatus::CANCELLED) + 1>
            status{};
        std::vector<MethodHandles> methods;
    };

    // Per reactor, padded to its own cache line: the request path updates
    // these counters on every call, so sharing one global atomic across all
    // reactors would serialize them on a single cache line.
    //
    // Each endpoint's counters are written only by that endpoint's reactor
    // thread, so a relaxed load + store is enough and avoids the exclusive
    // monitor that an atomic read-modify-write (fetch_add) needs on aarch64.
    // The metric handles that sit beside them are single writer for the same
    // reason, which is why resolving a series needs no lock.
    struct alignas(64) EndpointCounters {
        std::atomic<std::uint64_t> requests{0};
        std::atomic<std::uint64_t> failures{0};
        std::atomic<std::uint32_t> inflight{0};
        // "ip:port" this endpoint answers on. Written once by start(), before
        // the reactor serves traffic, and read by the request path afterwards.
        std::string endpoint;
        MetricHandles metrics;
    };

    static void bump(std::atomic<std::uint64_t>& counter) noexcept {
        counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }

    // Returns the handle cache for `registry`, clearing it when the registry was
    // detached or replaced so that no handle outlives the registry that owns it.
    static MetricHandles& handles_for(EndpointCounters& counters, metrics::Registry* registry) {
        MetricHandles& handles = counters.metrics;
        if (handles.registry != registry) {
            handles = MetricHandles{};
            handles.registry = registry;
        }
        return handles;
    }

    // Resolves one series and caches the pointer. A resolution that fails (bad
    // name, quota exhausted) leaves the slot empty and is reported once per
    // attach, never on a per request path.
    static MetricSeries* resolve(metrics::Registry& registry, MetricSeries*& slot,
                                 std::string_view name, std::string_view help,
                                 metrics::Registry::Type type, metrics::Registry::Labels labels) {
        if (slot != nullptr) {
            return slot;
        }
        const Expected<MetricSeries*> sample = registry.series(name, help, type, labels);
        if (!sample) {
            TINYRPC_LOG_WARN("cannot register metric %.*s: %s", static_cast<int>(name.size()),
                             name.data(), std::string(to_string(sample.error())).c_str());
            return nullptr;
        }
        slot = sample.value();
        return slot;
    }

    void note_request(EndpointCounters& counters) {
        bump(counters.requests);
        metrics::Registry* registry = metrics_.load(std::memory_order_acquire);
        if (registry == nullptr) {
            handles_for(counters, nullptr);
            return;
        }
        MetricHandles& handles = handles_for(counters, registry);
        if (MetricSeries* sample =
                resolve(*registry, handles.requests, "tinyrpc_rpc_requests_total",
                        "Unary RPC requests received", metrics::Registry::Type::Counter,
                        {{"endpoint", counters.endpoint}})) {
            sample->add();
        }
    }

    void note_failure(EndpointCounters& counters) {
        bump(counters.failures);
        metrics::Registry* registry = metrics_.load(std::memory_order_acquire);
        if (registry == nullptr) {
            return;
        }
        MetricHandles& handles = handles_for(counters, registry);
        if (MetricSeries* sample =
                resolve(*registry, handles.failures, "tinyrpc_rpc_failures_total",
                        "Unary RPC requests that failed", metrics::Registry::Type::Counter,
                        {{"endpoint", counters.endpoint}})) {
            sample->add();
        }
    }

    // Records the per-status counter, and for a service that is actually
    // registered the per (service, method) counter and one latency observation.
    // An unknown service is deliberately not broken out by name: the label would
    // be peer controlled and would let a stream of junk requests grow the
    // registry.
    void note_rpc(EndpointCounters& counters, std::string_view service, std::string_view method,
                  bool known_service, codec::RpcStatus status, double handler_seconds) {
        metrics::Registry* registry = metrics_.load(std::memory_order_acquire);
        if (registry == nullptr) {
            return;
        }
        MetricHandles& handles = handles_for(counters, registry);

        const std::size_t index = static_cast<std::size_t>(status);
        if (index < handles.status.size()) {
            if (MetricSeries* sample =
                    resolve(*registry, handles.status[index], "tinyrpc_rpc_status_total",
                            "Unary RPC responses by status", metrics::Registry::Type::Counter,
                            {{"endpoint", counters.endpoint}, {"status", status_label(status)}})) {
                sample->add();
            }
        }
        if (!known_service) {
            return;
        }
        // Per endpoint latency keeps a slice per listener without multiplying the
        // per method families, which would put endpoint count * method count
        // series in the registry.
        if (MetricSeries* sample =
                resolve(*registry, handles.latency, "tinyrpc_rpc_endpoint_handler_seconds",
                        "Handler latency in seconds, per listening endpoint",
                        metrics::Registry::Type::Histogram, {{"endpoint", counters.endpoint}})) {
            sample->observe(handler_seconds);
        }

        MethodHandles* method_handles = find_method(handles, service, method);
        if (method_handles == nullptr) {
            if (handles.methods.size() >= SERVER_MAX_METHOD_METRIC_COUNT) {
                TINYRPC_LOG_WARN("per method metric cardinality is capped at %zu entries",
                                 SERVER_MAX_METHOD_METRIC_COUNT);
                return;
            }
            handles.methods.push_back(MethodHandles{std::string(service), std::string(method)});
            method_handles = &handles.methods.back();
            resolve(*registry, method_handles->requests, "tinyrpc_rpc_method_requests_total",
                    "Unary RPC requests by service and method", metrics::Registry::Type::Counter,
                    {{"service", method_handles->service}, {"method", method_handles->method}});
            resolve(*registry, method_handles->latency, "tinyrpc_rpc_handler_seconds",
                    "Handler latency in seconds", metrics::Registry::Type::Histogram,
                    {{"service", method_handles->service}, {"method", method_handles->method}});
        }
        if (method_handles->requests != nullptr) {
            method_handles->requests->add();
        }
        if (method_handles->latency != nullptr) {
            method_handles->latency->observe(handler_seconds);
        }
    }

    static MethodHandles* find_method(MetricHandles& handles, std::string_view service,
                                      std::string_view method) {
        for (MethodHandles& entry : handles.methods) {
            if (entry.service.size() != service.size() || entry.method.size() != method.size()) {
                continue;
            }
            if (std::memcmp(entry.service.data(), service.data(), service.size()) == 0 &&
                std::memcmp(entry.method.data(), method.data(), method.size()) == 0) {
                return &entry;
            }
        }
        return nullptr;
    }

    static std::string_view status_label(codec::RpcStatus status) noexcept {
        switch (status) {
            case codec::RpcStatus::OK:
                return "ok";
            case codec::RpcStatus::INVALID_REQUEST:
                return "invalid_request";
            case codec::RpcStatus::SERVICE_NOT_FOUND:
                return "service_not_found";
            case codec::RpcStatus::METHOD_NOT_FOUND:
                return "method_not_found";
            case codec::RpcStatus::DEADLINE_EXCEEDED:
                return "deadline_exceeded";
            case codec::RpcStatus::OVERLOADED:
                return "overloaded";
            case codec::RpcStatus::INTERNAL_ERROR:
                return "internal_error";
            case codec::RpcStatus::NOT_SUPPORTED:
                return "not_supported";
            case codec::RpcStatus::CANCELLED:
                return "cancelled";
        }
        return "unknown";
    }

    std::uint32_t total_inflight() const noexcept {
        std::uint32_t total = 0;
        for (const Endpoint& endpoint : endpoints_) {
            if (endpoint.counters != nullptr) {
                total += endpoint.counters->inflight.load(std::memory_order_relaxed);
            }
        }
        return total;
    }

    struct Endpoint {
        std::unique_ptr<EpollReactor> owned;
        EpollReactor* reactor = nullptr;
        std::unique_ptr<EndpointCounters> counters;
        std::shared_ptr<ConnectionManager> manager;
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

    const Handler* find_handler(std::string_view service) const noexcept {
        const ServiceTable* table = handlers_ptr_.load(std::memory_order_acquire);
        if (table == nullptr) {
            return nullptr;
        }
        for (const ServiceEntry& entry : *table) {
            if (entry.name.size() == service.size() &&
                std::memcmp(entry.name.data(), service.data(), service.size()) == 0) {
                return entry.handler.get();
            }
        }
        return nullptr;
    }

    // The endpoint label is the "ip:port" the listener answers on. Every reactor
    // shares that one listener, so all endpoints carry the same value; it is only
    // known once the port is bound, which is why it is set from start() rather
    // than from the constructor. Clearing the handle cache makes a restart on a
    // different port re-resolve its series instead of recording into the series
    // of the address it used to serve.
    void set_endpoint_labels(std::string_view ip, std::uint16_t port) {
        std::string label(ip);
        label += ':';
        label += std::to_string(port);
        for (Endpoint& endpoint : endpoints_) {
            if (endpoint.counters == nullptr) {
                continue;
            }
            endpoint.counters->endpoint = label;
            endpoint.counters->metrics = MetricHandles{};
        }
    }

    // Undoes start_shared() for the reactors that came up before a failure, so
    // a failed start() leaves no idle timer and no half published port behind.
    void rollback_start(std::size_t started_endpoints) noexcept {
        port_ = 0;
        for (std::size_t index = 0; index < started_endpoints; ++index) {
            endpoints_[index].manager->stop();
        }
    }

    // Runs on the first reactor: accepts every pending peer and hands it to the
    // next reactor in turn, so connection load is even regardless of the
    // kernel's SO_REUSEPORT hash.
    bool accept_round_robin() {
        for (;;) {
            auto accepted = accept_connection(acceptor_->fd());
            if (!accepted.has_value()) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    return true;
                }
                if (errno == EINTR) {
                    continue;
                }
                TINYRPC_LOG_WARN("accept failed: errno=%d", errno);
                return true;
            }
            const std::size_t target = accept_dispatcher_.next();
            if (target == 0) {
                const Expected<void> adopted = endpoints_[0].manager->adopt(std::move(*accepted));
                if (!adopted.has_value()) {
                    TINYRPC_LOG_WARN("round robin dispatch rejected a connection on reactor 0: %s",
                                     std::string(tinyrpc::to_string(adopted.error())).c_str());
                }
                continue;
            }
            // The posted task may never run if the reactor stops first, and it
            // runs on another thread, so both the fd and the manager are held
            // through shared ownership rather than a bare pointer.
            std::shared_ptr<ConnectionManager> manager = endpoints_[target].manager;
            auto socket = std::make_shared<FdGuard>(accepted->release());
            endpoints_[target].reactor->post([manager, socket] {
                const Expected<void> adopted = manager->adopt(std::move(*socket));
                if (!adopted.has_value()) {
                    // A peer that is dropped here has already completed the
                    // handshake, so the rejection has to be visible.
                    TINYRPC_LOG_WARN("round robin dispatch rejected a connection: %s",
                                     std::string(tinyrpc::to_string(adopted.error())).c_str());
                }
            });
        }
    }

    bool handle_frame(Connection& connection, const codec::Frame& frame,
                      EndpointCounters& counters) {
        if (frame.header.type != codec::MessageType::UNARY_REQUEST) {
            TINYRPC_LOG_WARN("connection id=%llu sent a non unary request frame", connection.id());
            note_failure(counters);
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
            note_failure(counters);
            return true;
        }

        // Single writer (this reactor thread); graceful shutdown only needs an
        // approximate read, so a relaxed load + store beats an atomic RMW.
        counters.inflight.store(counters.inflight.load(std::memory_order_relaxed) + 1,
                                std::memory_order_relaxed);
        note_request(counters);
        auto status = codec::RpcStatus::OK;
        Buffer response;
        // Only the handler call is timed. Framing, socket work and queueing are
        // deliberately outside the histogram, because operator capacity and
        // timeout decisions are about service time, not about transport cost.
        double handler_seconds = 0.0;

        const std::string_view service_name = frame.service_name.as_string_view();
        const std::string_view method_name = frame.method_name.as_string_view();
        const Handler* handler = find_handler(service_name);
        if (handler == nullptr) {
            status = codec::RpcStatus::SERVICE_NOT_FOUND;
            note_failure(counters);
            TINYRPC_LOG_WARN("request id=%llu references unknown service %.*s",
                             frame.header.request_id, static_cast<int>(service_name.size()),
                             service_name.data());
        } else {
            const bool timed = metrics_.load(std::memory_order_acquire) != nullptr;
            const auto started = Clock::now();
            Expected<Buffer> handled = (*handler)(method_name, frame.payload);
            if (timed) {
                handler_seconds = std::chrono::duration<double>(Clock::now() - started).count();
            }
            if (!handled) {
                status = status_for(handled.error());
                note_failure(counters);
                TINYRPC_LOG_WARN("request id=%llu %.*s.%.*s failed: %s", frame.header.request_id,
                                 static_cast<int>(service_name.size()), service_name.data(),
                                 static_cast<int>(method_name.size()), method_name.data(),
                                 std::string(tinyrpc::to_string(handled.error())).c_str());
            } else {
                response = std::move(handled.value());
                TINYRPC_LOG_DEBUG("request id=%llu %.*s.%.*s served (%zu bytes)",
                                  frame.header.request_id, static_cast<int>(service_name.size()),
                                  service_name.data(), static_cast<int>(method_name.size()),
                                  method_name.data(), response.size());
            }
        }

        codec::FrameHeader header;
        header.type = codec::MessageType::UNARY_RESPONSE;
        header.status = status;
        header.request_id = frame.header.request_id;

        const Expected<void> sent =
            connection.send_frame(header, frame.service_name, frame.method_name, response.view());
        counters.inflight.store(counters.inflight.load(std::memory_order_relaxed) - 1,
                                std::memory_order_relaxed);
        note_rpc(counters, service_name, method_name, handler != nullptr, status, handler_seconds);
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
    // Shared listener of the reactor pool, registered on the first reactor.
    std::unique_ptr<tinyrpc::detail::AcceptHandler> acceptor_;
    net::AcceptDispatcher accept_dispatcher_{1};
    std::vector<Endpoint> endpoints_;
    std::vector<std::thread> threads_;

    struct ServiceEntry {
        std::string name;
        std::shared_ptr<Handler> handler;
    };
    using ServiceTable = std::vector<ServiceEntry>;

    mutable std::mutex handlers_mutex_;  // writers only
    std::shared_ptr<const ServiceTable> handlers_owner_;
    std::atomic<const ServiceTable*> handlers_ptr_{nullptr};
    std::vector<std::shared_ptr<const ServiceTable>> retired_;
    std::atomic<metrics::Registry*> metrics_{nullptr};
    std::atomic<bool> draining_{false};
    std::atomic<bool> shutdown_started_{false};
};

}  // namespace tinyrpc::rpc

#endif  // TINYRPC_RPC_RPC_SERVER_HPP
