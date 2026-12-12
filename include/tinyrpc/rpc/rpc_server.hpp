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
#include <unordered_map>
#include <utility>
#include <vector>

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/concurrency/thread_pool.hpp"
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
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/trace/exporter.hpp"
#include "tinyrpc/trace/sampler.hpp"
#include "tinyrpc/trace/span.hpp"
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

    // One in-flight async request. The context owns the service and method names
    // and the request bytes, because the frame's views point into the connection's
    // read buffer and that buffer is reused as soon as the frame is consumed.
    //
    // reply() hops back to the reactor that owns the connection, so a handler may
    // run on any thread and never touches a socket. It is idempotent: the second
    // call on one context is dropped, which keeps a handler that answers from both
    // its success and its error path from writing two frames for one request.
    class RequestContext {
    public:
        RequestContext(RequestContext&& other) noexcept = default;
        RequestContext& operator=(RequestContext&& other) noexcept = default;

        const std::string& service() const noexcept { return state_->service; }

        const std::string& method() const noexcept { return state_->method; }

        std::uint64_t request_id() const noexcept { return state_->request_id; }

        // Deadline, trace id and span id the caller attached, if any. Empty for a
        // peer that negotiated version 1, so a handler must treat every field as
        // optional.
        const codec::FrameMetadata& metadata() const noexcept { return state_->metadata; }

        // Queues the response. Empty `response` replies with the status that the
        // error maps to; a context destroyed without a reply leaves the caller
        // waiting until its own deadline, so a handler must always answer.
        void reply(Expected<Buffer> response) const {
            if (state_ == nullptr || state_->replied.exchange(true, std::memory_order_acq_rel)) {
                return;
            }
            state_->complete(std::move(response));
        }

        // True once the caller has cancelled this request. A cancel asks a handler to
        // stop, it does not make one stop: a handler that is already past its last check
        // simply finishes, and its answer is dropped by the caller.
        //
        // Only a handler that runs off the reactor thread can ever see this turn true. A
        // handler on the reactor thread holds that thread for the whole call, so the next
        // frame — the cancel — is not read until the answer has already gone out.
        bool cancelled() const noexcept {
            return state_ != nullptr && state_->cancelled.load(std::memory_order_acquire);
        }

    private:
        friend class RpcServer;

        struct State {
            std::function<void(Expected<Buffer>&&)> complete;
            std::string service;
            std::string method;
            std::uint64_t request_id = 0;
            codec::FrameMetadata metadata;
            std::atomic<bool> replied{false};
            // Set by a cancel frame on the reactor thread and read by the handler on a
            // worker thread, which is the only pair that can race here.
            std::atomic<bool> cancelled{false};
        };

        explicit RequestContext(std::shared_ptr<State> state) : state_(std::move(state)) {}

        std::shared_ptr<State> state_;
    };

    // Runs on a worker thread with the request bytes handed over, and answers
    // through the context. Only services registered with register_async_service
    // take this path.
    using AsyncHandler = std::function<void(RequestContext context, Buffer request)>;

    struct Options {
        ConnectionManager::Options connections;

        // Worker threads that run async handlers. Zero, the default, keeps every
        // handler on the reactor thread: the v1 behaviour, and the only mode in
        // which a blocking handler stalls the connections it shares a reactor
        // with.
        std::size_t worker_count = 0;

        // Queue capacity and idle timeout of that pool. Its size is fixed to
        // worker_count, so a burst is absorbed by the queue and then rejected
        // with OVERLOADED instead of growing the thread count behind the
        // operator's back.
        ThreadPool::Options workers;

        // Span pipeline. An exporter is what switches tracing on: with none set, the
        // request path does no id work and reads no clock beyond what it already did,
        // and the trace ids in the metadata are only logged and forwarded.
        std::shared_ptr<trace::Exporter> exporter;

        // Verdict per request, taken from the trace id so every hop of one trace
        // agrees. Empty keeps everything, which is the sensible default while a
        // deployment brings tracing up before deciding on a rate.
        std::shared_ptr<trace::Sampler> sampler;

        // Policy links that see every routed request before it reaches a handler:
        // auth, audit, per method capacity. Empty by default, and an empty chain costs
        // one branch on the request path.
        InterceptorChain interceptors;

        // Payload compression, null when this server sends and accepts plain payloads
        // only. The switch is the pointer: installed, its feature bit is what the PING
        // advertises, and a peer that answers nothing then sends nothing compressed. A
        // process keeps one instance for all its endpoints, because the compressor holds
        // no per-connection state.
        std::shared_ptr<const codec::Compressor> compressor;
    };

    explicit RpcServer(EpollReactor& reactor,
                       ConnectionManager::Options options = ConnectionManager::Options{})
        : RpcServer(reactor, only_connections(std::move(options))) {}

    // External reactor mode with an async handler pool.
    explicit RpcServer(EpollReactor& reactor, Options options) : options_(std::move(options)) {
        interceptors_ = options_.interceptors;
        Endpoint endpoint;
        endpoint.reactor = &reactor;
        endpoint.counters = std::make_unique<EndpointCounters>();
        endpoints_.push_back(std::move(endpoint));
        // The frame handler keeps this pointer for the lifetime of the endpoint,
        // so it must never dangle: endpoints_ is filled once, in the constructor,
        // and nothing is pushed after the element the pointer refers to.
        Endpoint* handle = &endpoints_.back();
        handle->manager = std::make_shared<ConnectionManager>(
            reactor,
            [this, handle](Connection& connection, const codec::Frame& frame) {
                return handle_frame(connection, frame, *handle);
            },
            options_.connections);
    }

    // One reactor thread per endpoint; a single listener dispatches accepted
    // connections round-robin across them. Kept below SERVER_MAX_ENDPOINT_COUNT.
    explicit RpcServer(std::size_t reactor_count,
                       ConnectionManager::Options options = ConnectionManager::Options{})
        : RpcServer(reactor_count, only_connections(std::move(options))) {}

    explicit RpcServer(std::size_t reactor_count, Options options)
        : options_(std::move(options)), owns_reactors_(true) {
        interceptors_ = options_.interceptors;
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
            endpoints_.push_back(std::move(endpoint));
            Endpoint* handle = &endpoints_.back();
            handle->manager = std::make_shared<ConnectionManager>(
                *handle->reactor,
                [this, handle](Connection& connection, const codec::Frame& frame) {
                    return handle_frame(connection, frame, *handle);
                },
                options_.connections);
        }
    }

    ~RpcServer() { stop(); }

    RpcServer(const RpcServer&) = delete;
    RpcServer& operator=(const RpcServer&) = delete;

    Expected<void> register_service(std::string name, Handler handler) {
        if (!handler) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        return publish_service(std::move(name), std::make_shared<Handler>(std::move(handler)),
                               nullptr, "sync");
    }

    // Registers a service whose handler runs on the worker pool. Refused when the
    // server was built without workers: silently running it on the reactor thread
    // would be the opposite of what the caller asked for.
    Expected<void> register_async_service(std::string name, AsyncHandler handler) {
        if (!handler) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (options_.worker_count == 0) {
            TINYRPC_LOG_ERROR("service %s is async but the server has no worker threads",
                              name.c_str());
            return ErrorCode::INVALID_ARGUMENT;
        }
        return publish_service(std::move(name), nullptr,
                               std::make_shared<AsyncHandler>(std::move(handler)), "async");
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
            const Expected<void> workers = start_workers();
            if (!workers) {
                endpoints_[0].manager->stop();
                port_ = 0;
                return workers.error();
            }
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
        const Expected<void> workers = start_workers();
        if (!workers) {
            acceptor_.reset();
            rollback_start(started_endpoints);
            return workers.error();
        }
        TINYRPC_LOG_INFO("rpc server ready: %zu reactor(s), %zu service(s), port %u",
                         endpoints_.size(), service_count(), port_);
        return make_ok();
    }

    // Starts the async worker pool once the listener is up, so a failed bind
    // never leaves threads behind. The pool is sized exactly to worker_count:
    // a burst waits in the bounded queue and is then rejected with OVERLOADED
    // instead of a thread count that drifts with the load.
    Expected<void> start_workers() {
        if (options_.worker_count == 0) {
            return make_ok();
        }
        ThreadPool::Options pool = options_.workers;
        pool.min_workers = options_.worker_count;
        pool.max_workers = options_.worker_count;
        workers_ = std::make_unique<ThreadPool>(pool);
        const Expected<void> started = workers_->start();
        if (!started) {
            workers_.reset();
            return started.error();
        }
        TINYRPC_LOG_INFO("async handler pool ready: %zu worker(s)", options_.worker_count);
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

    // Closes the listeners and the reactors. Async replies that are still queued
    // or running are not awaited: stop() is the hard path, shutdown() is the one
    // that drains. The pool goes first so the completions it produces land on a
    // reactor that is still running.
    void stop() {
        workers_.reset();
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
        MetricSeries* queue = nullptr;
        std::array<MetricSeries*, static_cast<std::size_t>(codec::RpcStatus::UNAUTHENTICATED) + 1>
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

    // Reactor thread: how long an async request waited for a worker. Kept apart
    // from the handler histograms so a saturated pool reads as queueing rather
    // than as slow handlers, and labelled by endpoint only to bound cardinality
    // the same way the endpoint latency is.
    void note_queue(EndpointCounters& counters, double queue_seconds) {
        metrics::Registry* registry = metrics_.load(std::memory_order_acquire);
        if (registry == nullptr) {
            return;
        }
        MetricHandles& handles = handles_for(counters, registry);
        if (MetricSeries* sample =
                resolve(*registry, handles.queue, "tinyrpc_rpc_queue_seconds",
                        "Time an async request waited for a worker, per listening endpoint",
                        metrics::Registry::Type::Histogram, {{"endpoint", counters.endpoint}})) {
            sample->observe(queue_seconds);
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
            case codec::RpcStatus::UNAUTHENTICATED:
                return "unauthenticated";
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

    // One published service. Exactly one of the two handlers is set: a service
    // is either synchronous on the reactor thread or asynchronous on the pool.
    struct ServiceEntry {
        std::string name;
        std::shared_ptr<Handler> handler;
        std::shared_ptr<AsyncHandler> async_handler;
    };
    using ServiceTable = std::vector<ServiceEntry>;

    const ServiceEntry* find_entry(std::string_view service) const noexcept {
        const ServiceTable* table = handlers_ptr_.load(std::memory_order_acquire);
        if (table == nullptr) {
            return nullptr;
        }
        for (const ServiceEntry& entry : *table) {
            if (entry.name.size() == service.size() &&
                std::memcmp(entry.name.data(), service.data(), service.size()) == 0) {
                return &entry;
            }
        }
        return nullptr;
    }

    // Shared body of the two registration entry points. The table is published
    // only after every check passed, so a rejected registration leaves the
    // visible service set untouched.
    Expected<void> publish_service(std::string name, std::shared_ptr<Handler> handler,
                                   std::shared_ptr<AsyncHandler> async_handler, const char* kind) {
        if (name.empty() || name.size() > RPC_MAX_SERVICE_NAME_LENGTH) {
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
        next->push_back(ServiceEntry{name, std::move(handler), std::move(async_handler)});
        TINYRPC_LOG_INFO("registered %s service %s", kind, name.c_str());
        handlers_owner_ = std::move(next);
        handlers_ptr_.store(handlers_owner_.get(), std::memory_order_release);
        return make_ok();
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

    // A PING is answered on the reactor thread: it allocates no worker task,
    // takes no in-flight slot and is not counted as a request, so a client can
    // negotiate without moving the request metrics. The answer always carries
    // this build's own range, which is what lets a peer that shares no version
    // report what is supported instead of guessing at a closed socket.
    //
    // An accepted offer is also remembered on the connection: the version is the
    // top of the overlap, and every later frame on this socket is checked against
    // it. The connection stays open on a rejected offer: the answer has to leave the
    // socket first, and the peer is the one that decides to hang up.
    bool handle_ping(Connection& connection, const codec::Frame& frame) {
        constexpr codec::ProtocolVersionRange local{RPC_PROTOCOL_VERSION_MIN,
                                                    RPC_PROTOCOL_VERSION_MAX};
        codec::RpcStatus status = codec::RpcStatus::OK;
        const Expected<codec::Negotiation> offer = codec::decode_negotiation(frame.payload);
        if (!offer) {
            status = codec::RpcStatus::INVALID_REQUEST;
            TINYRPC_LOG_WARN("connection id=%llu sent a ping without a usable version range",
                             connection.id());
        } else if (!codec::ranges_overlap(offer->range, local)) {
            status = codec::RpcStatus::NOT_SUPPORTED;
            TINYRPC_LOG_WARN("connection id=%llu speaks protocol %u..%u, this server %u..%u",
                             connection.id(), offer->range.min, offer->range.max, local.min,
                             local.max);
        }

        // The answer's feature bits are this build's own, not a copy of the offer: the
        // client learns what it may send from them, and a server without a compressor
        // advertises none, so the client keeps sending plain payloads.
        codec::Negotiation answer_negotiation;
        answer_negotiation.range = local;
        answer_negotiation.features =
            options_.compressor == nullptr ? 0U : options_.compressor->feature();
        std::uint8_t answer[RPC_PING_PAYLOAD_SIZE];
        codec::encode_negotiation(answer_negotiation, answer);
        codec::FrameHeader header;
        header.type = codec::MessageType::PING;
        header.status = status;
        header.request_id = frame.header.request_id;
        const Expected<void> sent = connection.send_frame(header, BufferView{}, BufferView{},
                                                          BufferView(answer, sizeof(answer)));
        if (!sent) {
            TINYRPC_LOG_WARN("cannot answer the ping of connection id=%llu: %s", connection.id(),
                             std::string(tinyrpc::to_string(sent.error())).c_str());
            return false;
        }
        if (status == codec::RpcStatus::OK) {
            connection.set_negotiated_version(codec::negotiated_version(offer->range, local));
            // Kept even when this server has no compressor: the bits describe the peer,
            // and a later renegotiation replaces them.
            connection.set_peer_features(offer->features);
        }
        return true;
    }

    // A cancel names a request the caller stopped waiting for, and is answered with
    // silence: the reply it asks us not to send is the entire point, and the connection
    // stays open for the calls that are still waiting on it.
    bool handle_cancel(Connection& connection, const codec::Frame& frame) {
        if (mark_cancelled(connection.id(), frame.header.request_id)) {
            TINYRPC_LOG_DEBUG("connection id=%llu cancelled request id=%llu", connection.id(),
                              frame.header.request_id);
        }
        return true;
    }

    // Requests running off the reactor, so a cancel can reach the handler that is running
    // them. Keyed by connection because a request id is only unique on the connection
    // that minted it, and held weakly because the task owns its state: a cancel for a
    // request that already finished finds nothing, which is the right answer.
    void note_inflight(std::uint64_t connection_id, std::uint64_t request_id,
                       const std::shared_ptr<RequestContext::State>& state) {
        std::lock_guard<std::mutex> lock(inflight_mutex_);
        inflight_[connection_id][request_id] = state;
    }

    void drop_inflight(std::uint64_t connection_id, std::uint64_t request_id) {
        std::lock_guard<std::mutex> lock(inflight_mutex_);
        const auto connection = inflight_.find(connection_id);
        if (connection == inflight_.end()) {
            return;
        }
        connection->second.erase(request_id);
        if (connection->second.empty()) {
            inflight_.erase(connection);
        }
    }

    bool mark_cancelled(std::uint64_t connection_id, std::uint64_t request_id) {
        std::lock_guard<std::mutex> lock(inflight_mutex_);
        const auto connection = inflight_.find(connection_id);
        if (connection == inflight_.end()) {
            return false;
        }
        const auto request = connection->second.find(request_id);
        if (request == connection->second.end()) {
            return false;
        }
        const std::shared_ptr<RequestContext::State> state = request->second.lock();
        if (state == nullptr) {
            connection->second.erase(request);
            return false;
        }
        state->cancelled.store(true, std::memory_order_release);
        return true;
    }

    static bool is_compressed(const codec::FrameHeader& header) noexcept {
        return (header.flags & static_cast<std::uint8_t>(codec::FrameFlags::COMPRESSED)) != 0U;
    }

    // Compresses a reply payload when the connection agreed on it and the payload is big
    // enough for the block to pay for itself. Returns true when `scratch` holds the bytes
    // to send instead, so the caller only has to set the flag.
    bool compress_reply(const Connection& connection, BufferView payload, Buffer& scratch) const {
        if (options_.compressor == nullptr || payload.size() < RPC_COMPRESSION_MIN_PAYLOAD_SIZE) {
            return false;
        }
        if ((connection.peer_features() & options_.compressor->feature()) == 0U) {
            return false;
        }
        if (!options_.compressor->compress(payload, scratch)) {
            return false;
        }
        return scratch.size() < payload.size();
    }

    bool handle_frame(Connection& connection, const codec::Frame& encoded, Endpoint& endpoint) {
        // A compressed payload is expanded here, once, before anything reads it: routing,
        // the chain and the handler then see the bytes the caller wrote and none of them
        // needs to know compression exists. The frame is copied rather than edited because
        // its views point into the decoder's read buffer.
        Buffer expanded;
        codec::Frame plain;
        const codec::Frame* source = &encoded;
        if (is_compressed(encoded.header)) {
            if (encoded.header.type != codec::MessageType::UNARY_REQUEST) {
                // Only a request payload may travel compressed. A control frame that
                // claims to would be answered from bytes nobody compressed, so it is
                // refused instead of guessed at.
                TINYRPC_LOG_WARN("connection id=%llu sent a compressed control frame type=%u",
                                 connection.id(), static_cast<unsigned>(encoded.header.type));
                note_failure(*endpoint.counters);
                return false;
            }
            if (options_.compressor == nullptr) {
                // The peer compressed without this server ever advertising the feature.
                TINYRPC_LOG_WARN(
                    "connection id=%llu compressed a payload that was never "
                    "negotiated",
                    connection.id());
                note_failure(*endpoint.counters);
                return false;
            }
            const Expected<void> unpacked = options_.compressor->decompress(
                encoded.payload, RPC_COMPRESSION_MAX_DECOMPRESSED_SIZE, expanded);
            if (!unpacked) {
                TINYRPC_LOG_WARN("connection id=%llu sent an unreadable compressed payload: %s",
                                 connection.id(),
                                 std::string(tinyrpc::to_string(unpacked.error())).c_str());
                note_failure(*endpoint.counters);
                return false;
            }
            plain = encoded;
            plain.payload = expanded.view();
            plain.header.flags = static_cast<std::uint8_t>(
                plain.header.flags & ~static_cast<std::uint8_t>(codec::FrameFlags::COMPRESSED));
            source = &plain;
        }
        const codec::Frame& frame = *source;
        EndpointCounters& counters = *endpoint.counters;
        if (frame.header.type == codec::MessageType::PING) {
            return handle_ping(connection, frame);
        }
        if (frame.header.type == codec::MessageType::STREAM_CANCEL) {
            return handle_cancel(connection, frame);
        }
        if (frame.header.type != codec::MessageType::UNARY_REQUEST) {
            TINYRPC_LOG_WARN("connection id=%llu sent a non unary request frame", connection.id());
            note_failure(counters);
            return false;
        }

        // The span of this request, inactive when no exporter is attached. Started
        // before routing so a request that is refused still produces one: a span
        // that says SERVICE_NOT_FOUND or DEADLINE_EXCEEDED is half the reason to
        // collect them.
        const trace::Span span = begin_span(frame.metadata);

        // The peer's metadata plus the ids this request runs under, so every log line
        // of the request names the same trace as the exported span. Without an
        // exporter the span is inactive and the frame's metadata stands as it
        // arrived, which is the untraced behavior of every earlier version.
        codec::FrameMetadata metadata = frame.metadata;
        if (span.active()) {
            metadata.trace_id = span.trace_id();
            metadata.span_id = span.span_id();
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
            export_span(span, frame.service_name.as_string_view(),
                        frame.method_name.as_string_view(), codec::RpcStatus::OVERLOADED);
            return true;
        }

        // Single writer (this reactor thread); graceful shutdown only needs an
        // approximate read, so a relaxed load + store beats an atomic RMW.
        counters.inflight.store(counters.inflight.load(std::memory_order_relaxed) + 1,
                                std::memory_order_relaxed);
        note_request(counters);

        // A request whose deadline has already passed is answered instead of
        // dispatched: the caller stopped waiting before the frame arrived, so
        // running the handler would only take a slot from a live call. Deadlines
        // that expire while a request is already running need a timer and are a
        // later change.
        const codec::RpcStatus deadline_verdict = expired_deadline(metadata);
        if (deadline_verdict != codec::RpcStatus::OK) {
            note_failure(counters);
            TINYRPC_LOG_DEBUG("request id=%llu arrived after its deadline (status=%u)%s",
                              frame.header.request_id, static_cast<unsigned>(deadline_verdict),
                              codec::trace_log_fields(metadata).c_str());
            return send_reply(connection, endpoint, frame, deadline_verdict, Buffer{}, false, 0.0,
                              span);
        }

        const std::string_view service_name = frame.service_name.as_string_view();
        const std::string_view method_name = frame.method_name.as_string_view();
        const ServiceEntry* entry = find_entry(service_name);
        if (entry == nullptr) {
            TINYRPC_LOG_WARN("request id=%llu references unknown service %.*s%s",
                             frame.header.request_id, static_cast<int>(service_name.size()),
                             service_name.data(), codec::trace_log_fields(metadata).c_str());
            note_failure(counters);
            return send_reply(connection, endpoint, frame, codec::RpcStatus::SERVICE_NOT_FOUND,
                              Buffer{}, false, 0.0, span);
        }

        // The chain works on a copy of the metadata, so a link may resolve an identity
        // or attach something of its own without deciding what the handler sees: the
        // credential that proved the caller never reaches a service that could log it.
        codec::FrameMetadata chain_metadata = metadata;
        CallContext call(service_name, method_name, chain_metadata, frame.payload);
        call.connection_id = connection.id();
        call.request_id = frame.header.request_id;

        if (entry->async_handler != nullptr) {
            // The links run here, on the reactor, so auth and capacity decide before a
            // worker slot is spent. Their view of the outcome is therefore admission,
            // not completion: the answer itself leaves from the worker through reply().
            const Expected<Buffer> admitted = interceptors_.invoke(call, [&]() -> Expected<Buffer> {
                if (!dispatch_async(endpoint, entry->async_handler, connection.id(), frame,
                                    metadata, connection.peer_features(), span)) {
                    // The queue is full. The request never reached a handler, so the
                    // caller is told so right away instead of waiting for the pool.
                    return ErrorCode::OVERLOADED;
                }
                // Fills one slot of the per connection window. The decode loop stops
                // reading once it is full; the answering completion reopens it.
                connection.note_request_started();
                return Buffer{};
            });
            if (!admitted) {
                note_failure(counters);
                return send_reply(connection, endpoint, frame,
                                  codec::to_rpc_status(admitted.error()), Buffer{}, false, 0.0,
                                  span);
            }
            return true;
        }

        // Only the chain and the handler are timed. Framing, socket work and queueing
        // are deliberately outside the histogram, because operator capacity and
        // timeout decisions are about service time, not about transport cost.
        const bool timed = metrics_.load(std::memory_order_acquire) != nullptr;
        const auto started = Clock::now();
        Expected<Buffer> handled = interceptors_.invoke(call, [&]() -> Expected<Buffer> {
            return (*entry->handler)(method_name, frame.payload);
        });
        const double handler_seconds =
            timed ? std::chrono::duration<double>(Clock::now() - started).count() : 0.0;

        codec::RpcStatus status = codec::RpcStatus::OK;
        Buffer response;
        if (!handled) {
            status = codec::to_rpc_status(handled.error());
            note_failure(counters);
            TINYRPC_LOG_WARN("request id=%llu %.*s.%.*s failed: %s%s", frame.header.request_id,
                             static_cast<int>(service_name.size()), service_name.data(),
                             static_cast<int>(method_name.size()), method_name.data(),
                             std::string(tinyrpc::to_string(handled.error())).c_str(),
                             codec::trace_log_fields(metadata).c_str());
        } else {
            response = std::move(handled.value());
            TINYRPC_LOG_DEBUG("request id=%llu %.*s.%.*s served (%zu bytes)%s",
                              frame.header.request_id, static_cast<int>(service_name.size()),
                              service_name.data(), static_cast<int>(method_name.size()),
                              method_name.data(), response.size(),
                              codec::trace_log_fields(metadata).c_str());
        }

        return send_reply(connection, endpoint, frame, status, std::move(response), true,
                          handler_seconds, span);
    }

    // Hands one frame to the worker pool and returns whether it was accepted.
    // The frame's views point into the connection's read buffer, which is reused
    // as soon as this callback returns, so the payload is copied into a Buffer
    // owned by the task. Sharing those bytes instead of copying them needs a
    // refcounted read buffer and is left for a later change.
    bool dispatch_async(Endpoint& endpoint, const std::shared_ptr<AsyncHandler>& handler,
                        std::uint64_t connection_id, const codec::Frame& frame,
                        const codec::FrameMetadata& metadata, std::uint32_t peer_features,
                        const trace::Span& span) {
        auto state = std::make_shared<RequestContext::State>();
        state->service = std::string(frame.service_name.as_string_view());
        state->method = std::string(frame.method_name.as_string_view());
        state->request_id = frame.header.request_id;
        // Copied, not referenced: the frame's views point into the connection's
        // read buffer, and so does the metadata block it was parsed from. The ids in
        // it are the ones the span was started with, minted ones included, so a
        // handler that forwards this context continues the same trace.
        state->metadata = metadata;

        const bool timed = metrics_.load(std::memory_order_acquire) != nullptr;
        const auto dispatched = Clock::now();
        // Built once here, because the completion runs on a thread that no longer
        // has the frame: the trace ids travel with the request, so the log line
        // written after the handler returns can still name the trace.
        std::string trace_fields = codec::trace_log_fields(frame.metadata);
        // Written by the worker when it picks the task up and read by the
        // completion: an atomic, because a handler is free to answer from yet
        // another thread. Shared rather than stored in the state, so the
        // completion never has to hold the state it belongs to.
        auto queue_micros = std::make_shared<std::atomic<std::uint64_t>>(0);
        // Id of the deadline timer guarding this request, 0 when there is none.
        // Written and read on the reactor thread only, so a plain value behind a
        // shared_ptr is enough: the completion needs it to cancel, and it outlives
        // this call.
        auto deadline_timer = std::make_shared<std::uint64_t>(0);
        // The completion runs on a worker thread, so it hops back to the reactor
        // that owns the connection before touching the connection, its counters
        // or the metrics registry. Captures are per-POD plus a weak reference to
        // the manager, which keeps a completion that arrives after stop() from
        // reaching a destroyed manager.
        state->complete = [this, counters = endpoint.counters.get(),
                           manager = std::weak_ptr<ConnectionManager>(endpoint.manager),
                           reactor = endpoint.reactor, connection_id,
                           request_id = state->request_id, service = state->service,
                           method = state->method, dispatched, timed, queue_micros, deadline_timer,
                           trace_fields, span, peer_features](Expected<Buffer>&& result) {
            reactor->post([this, counters, manager, connection_id, request_id, service, method,
                           dispatched, timed, queue_micros, deadline_timer, trace_fields, span,
                           peer_features, result = std::move(result)]() mutable {
                // The request is answering, so its deadline no longer applies.
                if (*deadline_timer != 0) {
                    if (const std::shared_ptr<ConnectionManager> owner = manager.lock();
                        owner != nullptr) {
                        (void)owner->cancel_timer(*deadline_timer);
                    }
                    *deadline_timer = 0;
                }
                complete_async(counters, manager, connection_id, request_id, service, method,
                               std::move(result), dispatched, timed,
                               queue_micros->load(std::memory_order_relaxed), trace_fields, span,
                               peer_features);
            });
        };

        // Expiry while the handler runs. The timer answers through the same
        // reply-once gate as the handler, so whichever is first wins and the other
        // becomes a no-op: a handler that is simply slow is cut off with
        // DEADLINE_EXCEEDED and its slot returns to the window, while a handler
        // that answers in time cancels the timer above.
        //
        // Armed before the task reaches the pool, so the handler cannot answer
        // before the id is stored.
        if (frame.metadata.deadline_unix_ms.has_value()) {
            // Captures the state, not a RequestContext: the context is move only,
            // and the timer holds its own reference anyway.
            *deadline_timer = endpoint.manager->schedule_timer(
                deadline_delay_ms(*frame.metadata.deadline_unix_ms), [state]() {
                    RequestContext deadline_reply(state);
                    deadline_reply.reply(ErrorCode::DEADLINE_EXCEEDED);
                });
        }

        // Registered before the task reaches the pool, so a cancel cannot arrive for a
        // request that is running but not yet findable.
        note_inflight(connection_id, state->request_id, state);
        const Expected<void> queued = workers_->submit(
            [handler, state, queue_micros, dispatched, request = Buffer(frame.payload)]() mutable {
                const auto picked = Clock::now();
                queue_micros->store(
                    static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::microseconds>(picked - dispatched)
                            .count()),
                    std::memory_order_relaxed);
                (*handler)(RequestContext(state), std::move(request));
            });
        if (!queued) {
            drop_inflight(connection_id, state->request_id);
            TINYRPC_LOG_WARN("worker pool rejected request id=%llu: %s%s", frame.header.request_id,
                             std::string(tinyrpc::to_string(queued.error())).c_str(),
                             trace_fields.c_str());
            return false;
        }
        return true;
    }

    // Reactor thread: writes the answer of an async request and closes its
    // inflight window. `dispatched` is when the frame was queued and
    // `queue_micros` when a worker picked it up, so the two histograms split the
    // wait for a worker from the time the handler itself took. `trace_fields` is
    // the request's trace context, formatted at dispatch.
    void complete_async(EndpointCounters* counters, const std::weak_ptr<ConnectionManager>& manager,
                        std::uint64_t connection_id, std::uint64_t request_id,
                        const std::string& service, const std::string& method,
                        Expected<Buffer> result, Clock::time_point dispatched, bool timed,
                        std::uint64_t queue_micros, const std::string& trace_fields,
                        const trace::Span& span, std::uint32_t peer_features) {
        // The request is leaving whether it was answered, cancelled or timed out, so it
        // stops being a cancel target here and not at any of those three exits.
        drop_inflight(connection_id, request_id);
        codec::RpcStatus status = codec::RpcStatus::OK;
        Buffer response;
        if (!result) {
            status = codec::to_rpc_status(result.error());
            note_failure(*counters);
            TINYRPC_LOG_WARN(
                "request id=%llu %s.%s failed: %s%s", request_id, service.c_str(), method.c_str(),
                std::string(tinyrpc::to_string(result.error())).c_str(), trace_fields.c_str());
        } else {
            response = std::move(result.value());
        }
        const double elapsed =
            timed ? std::chrono::duration<double>(Clock::now() - dispatched).count() : 0.0;
        const double queued = static_cast<double>(queue_micros) / 1'000'000.0;
        // Service time for this path starts when a worker picked the task up, so
        // a saturated pool shows up as queueing instead of as slow handlers.
        const double served = elapsed > queued ? elapsed - queued : 0.0;

        codec::FrameHeader header;
        header.type = codec::MessageType::UNARY_RESPONSE;
        header.status = status;
        header.request_id = request_id;
        // The connection is not reachable from here (this runs on the reactor, but the
        // peer's features were read when the request was dispatched), so the bits travel
        // with the completion.
        Buffer squeezed;
        BufferView payload = response.view();
        if (options_.compressor != nullptr && response.size() >= RPC_COMPRESSION_MIN_PAYLOAD_SIZE &&
            (peer_features & options_.compressor->feature()) != 0U &&
            options_.compressor->compress(response.view(), squeezed) &&
            squeezed.size() < response.size()) {
            header.flags |= static_cast<std::uint8_t>(codec::FrameFlags::COMPRESSED);
            payload = squeezed.view();
        }
        const std::shared_ptr<ConnectionManager> owner = manager.lock();
        if (owner == nullptr) {
            TINYRPC_LOG_WARN("dropping the reply to request id=%llu: the server is gone",
                             request_id);
        } else {
            const Expected<void> sent = owner->send_response(
                connection_id, header, BufferView(service.data(), service.size()),
                BufferView(method.data(), method.size()), payload);
            if (!sent && sent.error() != ErrorCode::NOT_FOUND) {
                TINYRPC_LOG_WARN("reply to request id=%llu failed: %s%s", request_id,
                                 std::string(tinyrpc::to_string(sent.error())).c_str(),
                                 trace_fields.c_str());
            }
        }
        // Method level metrics stay on for async services as well, so traffic per
        // service and method does not silently depend on where the handler runs.
        note_rpc(*counters, service, method, true, status, served);
        if (timed) {
            note_queue(*counters, queued);
        }
        // Closed after the outcome is recorded, so a caller that sees inflight at
        // zero also sees this request in the metrics.
        counters->inflight.store(counters->inflight.load(std::memory_order_relaxed) - 1,
                                 std::memory_order_relaxed);
        // Exported once, because this completion runs once: the reply-once gate
        // means the deadline timer and the handler cannot both land here, so a
        // request that was cut off produces one DEADLINE_EXCEEDED span rather than
        // one per participant.
        export_span(span, service, method, status);
    }

    // Tail shared by every reply path that already incremented inflight.
    // The counter is decremented after the frame is handed to the socket, so a
    // graceful shutdown that observes inflight == 0 can assume the answer left.
    // Milliseconds since the unix epoch. The deadline on the wire is absolute wall
    // clock, so this is the only clock the deadline checks read; the reactor's
    // steady clock stays for durations.
    static std::uint64_t wall_now_ms() noexcept {
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
    }

    // How long from now the wheel should wait, clamped to the wheel's useful
    // horizon. A deadline that has already passed gets 0, which fires on the next
    // tick rather than now: the frame was still dispatching, so the request may
    // have a little time left by the time the timer runs.
    static std::uint32_t deadline_delay_ms(std::uint64_t deadline_unix_ms) noexcept {
        const std::uint64_t now_ms = wall_now_ms();
        if (deadline_unix_ms <= now_ms) {
            return 0;
        }
        const std::uint64_t remaining = deadline_unix_ms - now_ms;
        return remaining > RPC_MAX_DEADLINE_TIMER_MS
                   ? static_cast<std::uint32_t>(RPC_MAX_DEADLINE_TIMER_MS)
                   : static_cast<std::uint32_t>(remaining);
    }

    // OK when the frame carries no deadline, or when that deadline is still in
    // the future. The comparison is against the wall clock because the deadline
    // is an absolute unix epoch value: a peer whose clock runs ahead gets its
    // requests answered with DEADLINE_EXCEEDED, which is the honest reading of a
    // deadline it already considers over.
    static codec::RpcStatus expired_deadline(const codec::FrameMetadata& metadata) noexcept {
        if (!metadata.deadline_unix_ms.has_value()) {
            return codec::RpcStatus::OK;
        }
        return wall_now_ms() >= *metadata.deadline_unix_ms ? codec::RpcStatus::DEADLINE_EXCEEDED
                                                           : codec::RpcStatus::OK;
    }

    bool send_reply(Connection& connection, Endpoint& endpoint, const codec::Frame& frame,
                    codec::RpcStatus status, Buffer response, bool routed, double handler_seconds,
                    const trace::Span& span) {
        codec::FrameHeader header;
        header.type = codec::MessageType::UNARY_RESPONSE;
        header.status = status;
        header.request_id = frame.header.request_id;
        Buffer squeezed;
        BufferView payload = response.view();
        if (compress_reply(connection, response.view(), squeezed)) {
            header.flags |= static_cast<std::uint8_t>(codec::FrameFlags::COMPRESSED);
            payload = squeezed.view();
        }
        const Expected<void> sent =
            connection.send_frame(header, frame.service_name, frame.method_name, payload);
        EndpointCounters& counters = *endpoint.counters;
        counters.inflight.store(counters.inflight.load(std::memory_order_relaxed) - 1,
                                std::memory_order_relaxed);
        note_rpc(counters, frame.service_name.as_string_view(), frame.method_name.as_string_view(),
                 routed, status, handler_seconds);
        // After the accounting, so a test that waits for the request to leave also
        // finds the span. A refused request exports one too: the status is the
        // interesting part.
        export_span(span, frame.service_name.as_string_view(), frame.method_name.as_string_view(),
                    status);
        if (!sent) {
            TINYRPC_LOG_WARN("connection id=%llu response send failed: %s", connection.id(),
                             std::string(tinyrpc::to_string(sent.error())).c_str());
            return false;
        }
        return true;
    }

    // Starts the span of one request: the ids the peer sent, or fresh ones when it
    // sent none, and then the sampler's verdict. Inactive when no exporter is
    // attached, which is the whole of the switch: an inactive span costs one branch
    // and no clock read.
    trace::Span begin_span(const codec::FrameMetadata& metadata) {
        if (options_.exporter == nullptr) {
            return trace::Span{};
        }
        const codec::TraceId trace_id =
            metadata.trace_id.has_value() ? *metadata.trace_id : trace::new_trace_id();
        // A peer that sent a trace id but no span id gets one: the span is still one
        // hop, and a hop with no id cannot be placed in the trace.
        const std::uint64_t span_id =
            metadata.span_id.has_value() ? *metadata.span_id : trace::new_span_id();
        const bool sampled =
            options_.sampler == nullptr ? true : options_.sampler->should_sample(trace_id);
        return trace::Span(trace_id, span_id, sampled);
    }

    // Hands one finished span to the exporter, if the sampler kept it. Called on the
    // reactor thread and never blocks beyond whatever the exporter does with the
    // record, which is why an exporter is documented as non blocking.
    void export_span(const trace::Span& span, std::string_view service, std::string_view method,
                     codec::RpcStatus status) {
        if (!span.sampled() || options_.exporter == nullptr) {
            return;
        }
        options_.exporter->export_span(
            span.record(service, method, status, trace::SpanKind::SERVER));
    }

    // Keeps the pre-Options constructors source compatible: they carry
    // connection settings only, and a server built that way has no workers.
    static Options only_connections(ConnectionManager::Options connections) {
        Options options;
        options.connections = std::move(connections);
        return options;
    }

    Options options_;
    bool owns_reactors_ = false;
    bool failed_ = false;
    std::uint16_t port_ = 0;
    // Shared listener of the reactor pool, registered on the first reactor.
    std::unique_ptr<tinyrpc::detail::AcceptHandler> acceptor_;
    net::AcceptDispatcher accept_dispatcher_{1};
    std::vector<Endpoint> endpoints_;
    std::vector<std::thread> threads_;
    // Created in start() and stopped before the reactors: a completion that is
    // still queued on a worker must find a running reactor to land on.
    std::unique_ptr<ThreadPool> workers_;

    mutable std::mutex handlers_mutex_;  // writers only
    std::shared_ptr<const ServiceTable> handlers_owner_;
    std::atomic<const ServiceTable*> handlers_ptr_{nullptr};
    std::vector<std::shared_ptr<const ServiceTable>> retired_;
    std::atomic<metrics::Registry*> metrics_{nullptr};
    std::atomic<bool> draining_{false};
    std::atomic<bool> shutdown_started_{false};
    // Async requests in flight, per connection. Written by the reactor that dispatched
    // them and by the worker completion, so the map has a mutex of its own rather than
    // riding on the handler table's.
    mutable std::mutex inflight_mutex_;
    std::unordered_map<std::uint64_t,
                       std::unordered_map<std::uint64_t, std::weak_ptr<RequestContext::State>>>
        inflight_;
    // Copied out of Options at construction: the chain is read on every request and
    // never mutated afterwards, so a request pays a vector walk and no lock.
    InterceptorChain interceptors_;
};

}  // namespace tinyrpc::rpc

#endif  // TINYRPC_RPC_RPC_SERVER_HPP
