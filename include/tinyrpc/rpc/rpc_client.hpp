#ifndef TINYRPC_RPC_RPC_CLIENT_HPP
#define TINYRPC_RPC_RPC_CLIENT_HPP

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/governance/circuit_breaker.hpp"
#include "tinyrpc/governance/load_balancer.hpp"
#include "tinyrpc/governance/rate_limiter.hpp"
#include "tinyrpc/idl/message_stream.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/resolver.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/registry/registry.hpp"
#include "tinyrpc/rpc/connection_pool.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/trace/exporter.hpp"
#include "tinyrpc/trace/sampler.hpp"
#include "tinyrpc/trace/span.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/mpsc_queue.hpp"

namespace tinyrpc::rpc {

// Strategy the facade builds for itself. All four share the same health
// isolation and failure feedback; only the choice of a healthy node differs.
// Anything outside this list can be supplied through set_balancer().
enum class LoadBalanceStrategy : std::uint8_t {
    RoundRobin,
    Random,
    WeightedRoundRobin,
    // Places a call by the routing key the caller hands to call() or open_stream(), so the
    // same key keeps arriving at the same node while the pool changes size. A call that
    // carries no key is spread like round robin.
    ConsistentHash,
};

// Composition knobs for RpcClient. Plain aggregate so a caller can brace
// initialize it and only name what it cares about.
struct RpcClientOptions {
    governance::HealthPolicy health{};
    governance::CircuitBreaker::Options breaker{};
    // Both must be positive for the limiter to run; either being zero disables
    // it, which is the cheap default for a client that is not rate shaped.
    double rate_per_second = 0.0;
    double burst_capacity = 0.0;
    ConnectionPoolOptions pool{};
    LoadBalanceStrategy strategy = LoadBalanceStrategy::RoundRobin;
    // Seed for the random strategy; ignored by the others.
    std::uint32_t random_seed = 0;
    // Where this client runs, for the strategies that know about zones: a node in
    // local_zone is preferred, and `strict` refuses to cross when that zone has no healthy
    // node. Empty means no preference.
    governance::ZonePolicy zone{};
    // Optional process wide channel ceiling, shared with the other pools of the
    // same process.
    std::shared_ptr<ConnectionBudget> budget;
};

// Client side facade that composes the governance components the framework
// already ships into one call path:
//
//   rate limiter -> load balancer -> per node channel pool -> circuit breaker
//                 -> RpcChannel::call -> report success/failure
//
// The pieces exist as standalone headers; without this class every caller has
// to re-derive the ordering and the feedback loops. A call is rejected fast with
// OVERLOADED when the bucket is dry, CIRCUIT_OPEN when the breaker is open, or
// NO_AVAILABLE_BACKEND when every node is isolated, and the chosen node's health
// is updated from the real outcome, so isolation and recovery actually happen.
//
// The breaker is consulted after a lease has been taken on purpose. A half-open
// breaker hands its single probe to the next caller, and a caller that then
// failed before touching the backend would keep that probe in flight forever;
// taking the lease first keeps the probe attached to a real attempt.
//
// The facade owns one ConnectionPool per backend node. The node pointers handed
// out by LoadBalancer::select() stay valid for the lifetime of the facade, and
// the node to pool mapping is published as an immutable table, so the call path
// takes no lock to find it.
//
// Attaching an exporter turns each attempt into one span covering the whole chain,
// including the rejections that never reach a backend; see set_trace_pipeline().
class RpcClient {
public:
    using Clock = std::chrono::steady_clock;
    using BackendNode = governance::BackendNode;
    using CircuitBreaker = governance::CircuitBreaker;
    using LoadBalancer = governance::LoadBalancer;
    using Options = RpcClientOptions;
    using TokenBucketRateLimiter = governance::TokenBucketRateLimiter;

    explicit RpcClient(Options options = Options{})
        : options_(std::move(options)),
          balancer_(make_balancer(options_)),
          breaker_(options_.breaker),
          limiter_(options_.rate_per_second, options_.burst_capacity),
          limiter_enabled_(options_.rate_per_second > 0.0 && options_.burst_capacity > 0.0) {}

    RpcClient(const RpcClient&) = delete;
    RpcClient& operator=(const RpcClient&) = delete;

    // Registers a backend and creates its channel pool. The name is for logging and for
    // matching registry deltas; host may be a name or a literal, and a name that resolves
    // to several addresses becomes one node per address. That is the first of the two
    // places allowed to resolve, the other being a registry delta -- both run on a
    // caller's thread, never on a reactor.
    Expected<void> add_node(std::string name, std::string host, std::uint16_t port,
                            std::uint32_t weight = 1, std::string zone = {}) {
        std::lock_guard<std::mutex> lock(mutex_);
        return add_node_locked(std::move(name), host, port, weight, std::move(zone));
    }

    // Attaches a registry and takes its first snapshot. Effective before the first call:
    // the designed use is a client that learns its backends from discovery, not one that
    // mixes a hand written table with a subscribed one.
    //
    // The watch callback only enqueues a delta -- it runs on the registry's thread, and a
    // callback that touched the balancer would be the data race section 2.3 of the plan
    // exists to avoid. Deltas are applied by apply_registry_deltas(), which every call
    // runs first, so a client that never calls it explicitly still follows the table.
    Expected<void> set_registry(std::unique_ptr<registry::Registry> discovery) {
        if (discovery == nullptr) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        const Expected<std::vector<registry::BackendNodeSpec>> snapshot = discovery->snapshot();
        if (!snapshot) {
            return snapshot.error();
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (registry_ != nullptr) {
                return ErrorCode::ALREADY_EXISTS;
            }
            for (const registry::BackendNodeSpec& spec : snapshot.value()) {
                const Expected<void> added =
                    add_node_locked(spec.name, spec.host, spec.port, spec.weight, spec.zone);
                if (!added) {
                    // A table with one unusable line is still a table: the rest of the
                    // snapshot is worth having, and the line is in the log.
                    TINYRPC_LOG_WARN("registry node %s was refused: %s", spec.name.c_str(),
                                     to_string(added.error()).data());
                }
            }
            if (pools_.empty()) {
                return ErrorCode::NO_AVAILABLE_BACKEND;
            }
            registry_ = std::move(discovery);
        }
        auto queue = std::make_shared<MpscQueue<registry::RegistryDelta>>(REGISTRY_DELTA_QUEUE_MAX);
        Expected<registry::Subscription> watched =
            registry_->watch([queue](const registry::RegistryDelta& delta) {
                registry::RegistryDelta copy = delta;
                if (!queue->try_push(std::move(copy))) {
                    // Losing a delta is recoverable -- the registry resends on its next
                    // snapshot -- while an unbounded queue is not. Saying so is the point.
                    TINYRPC_LOG_WARN(
                        "registry delta queue is full, dropping a delta of %zu node(s)",
                        delta.added.size() + delta.removed.size());
                }
            });
        if (!watched) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                registry_.reset();
            }
            return watched.error();
        }
        subscription_ = std::move(watched.value());
        deltas_ = std::move(queue);
        return make_ok();
    }

    // Applies up to `max_deltas` queued changes on this thread and returns how many it
    // took. Bounded because each one may resolve a name, and a burst should be spread
    // over several calls rather than stall one.
    std::size_t apply_registry_deltas(std::size_t max_deltas = REGISTRY_MAX_DELTAS_PER_APPLY) {
        if (deltas_ == nullptr) {
            return 0;
        }
        std::size_t applied = 0;
        registry::RegistryDelta delta;
        while (applied < max_deltas && deltas_->try_pop(delta)) {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const registry::BackendNodeSpec& spec : delta.added) {
                const Expected<void> added =
                    add_node_locked(spec.name, spec.host, spec.port, spec.weight, spec.zone);
                if (!added) {
                    TINYRPC_LOG_WARN("registry node %s was refused: %s", spec.name.c_str(),
                                     to_string(added.error()).data());
                }
            }
            for (const registry::BackendNodeSpec& spec : delta.changed) {
                update_placement_locked(spec);
            }
            for (const std::string& removed : delta.removed) {
                remove_nodes_locked(removed);
            }
            prune_draining_locked();
            publish_table_locked();
            ++applied;
        }
        return applied;
    }

    // Channels still held by a call, across every node this facade knows. A draining node
    // reaches zero once the calls that were already on it have finished, and that is the
    // moment its pool may be destroyed.
    std::size_t live_connection_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::size_t live = 0;
        for (const NodeSlot& slot : pools_) {
            live += slot.pool->live_count();
        }
        for (const DrainingPool& pool : draining_) {
            live += pool.pool->live_count();
        }
        return live;
    }

    std::size_t draining_node_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return draining_.size();
    }

    // Replaces the built-in strategy. Only valid before the first add_node(),
    // because the balancer owns the node objects the pool table points at.
    Expected<void> set_balancer(std::unique_ptr<LoadBalancer> balancer) {
        if (balancer == nullptr) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (!pools_.empty()) {
            TINYRPC_LOG_ERROR("the load balancer cannot be replaced after a node was added");
            return ErrorCode::INVALID_ARGUMENT;
        }
        balancer_ = std::move(balancer);
        return make_ok();
    }

    // Issues one unary call through the whole governance chain, as one traced attempt.
    // The optional routing key is what a consistent-hash balancer places a call by: two
    // calls carrying the same key reach the same node while the pool keeps its shape, and
    // the strategies that do not place by key ignore it. A retry of one call passes the same
    // key, or the retry would land on a node the first attempt never touched.
    Expected<Buffer> call(std::string_view service, std::string_view method, BufferView request,
                          std::uint32_t timeout_ms = 0, std::string_view routing_key = {}) {
        // Registry changes are applied here so a caller that only calls never has to poll.
        // The work is bounded, and resolution happens on this thread, which is not a
        // reactor.
        (void)apply_registry_deltas();
        // The pipeline is read once per call and carried through it: a reconfiguration
        // in flight then cannot start a span one way and export it another. The snapshot
        // stays alive because superseded ones are retired rather than freed.
        const TracePipeline* pipeline = pipeline_.load(std::memory_order_acquire);
        const bool traced = pipeline != nullptr && pipeline->exporter != nullptr;
        const codec::TraceId trace_id = call_trace_id(traced);
        // A fresh span id per attempt, never taken from the context: a caller that retries
        // a failed call then shows up as several attempts under one trace instead of one
        // span that hides where the time went.
        const std::uint64_t span_id = traced ? trace::new_span_id() : 0;

        const trace::Span span = begin_span(pipeline, trace_id, span_id);

        // Filled in once a backend was chosen, so the span can name the node even when
        // the call was rejected after the choice instead of on the wire.
        const BackendNode* node = nullptr;
        Expected<Buffer> result =
            call_once(service, method, request, timeout_ms, trace_id, span_id, routing_key, node);
        export_span(pipeline, span, service, method, result, node);
        return result;
    }

    // Span pipeline of this facade. The exporter is the switch, the same way it is on
    // a channel: with none set no span is produced, no id is minted and the wire
    // carries only the context the caller set.
    //
    // The pooled channels are deliberately left without a pipeline of their own. One
    // attempt has to produce one record, and the attempt is the facade's unit: it
    // covers the rate limiter, the balancer and the breaker as well as the wire, so a
    // call rejected before it touched a backend still leaves a trace. Attaching a
    // pipeline to a pooled channel would double every record.
    //
    // Exports run on the calling thread, so a sink here may block: the cost is the
    // caller's own call, not a reactor's.
    void set_trace_pipeline(std::shared_ptr<trace::Sampler> sampler,
                            std::shared_ptr<trace::Exporter> exporter) {
        auto pipeline = std::make_unique<TracePipeline>();
        pipeline->sampler = std::move(sampler);
        pipeline->exporter = std::move(exporter);
        const TracePipeline* published = pipeline.get();
        std::lock_guard<std::mutex> lock(mutex_);
        retired_pipelines_.push_back(std::move(pipeline));
        pipeline_.store(published, std::memory_order_release);
    }

    bool tracing() const noexcept {
        const TracePipeline* pipeline = pipeline_.load(std::memory_order_acquire);
        return pipeline != nullptr && pipeline->exporter != nullptr;
    }

    // Trace this facade stamps its attempts with. Zero means none: an untraced facade
    // leaves the wire as it was. Only the trace id is taken from the context, because
    // the span id belongs to the attempt — setting one here would make a retry
    // indistinguishable from the call it retried. Like the channel's context, this is a
    // plain member, so set it before issuing calls rather than while other threads are
    // inside call().
    void set_trace_context(codec::TraceId trace_id) noexcept { trace_id_ = trace_id; }

    // Adopts the trace of the request being served, so a handler that fans out on
    // behalf of its caller keeps the trace whole while still opening its own span.
    void set_trace_context(const codec::FrameMetadata& metadata) noexcept {
        trace_id_ = metadata.trace_id;
    }

    void clear_trace_context() noexcept { trace_id_.reset(); }

    LoadBalancer& balancer() noexcept { return *balancer_; }

    const LoadBalancer& balancer() const noexcept { return *balancer_; }

    CircuitBreaker& breaker() noexcept { return breaker_; }

    TokenBucketRateLimiter& limiter() noexcept { return limiter_; }

    std::size_t node_count() const noexcept { return balancer_->node_count(); }

    // Immutable snapshot of the tracing configuration, published once per
    // set_trace_pipeline() and retired rather than freed, so a call or a stream that holds
    // the old one keeps a live object until it is done with it. Public only because the
    // stream handle below names it; it is not part of the facade's API.
    struct TracePipeline {
        std::shared_ptr<trace::Sampler> sampler;
        std::shared_ptr<trace::Exporter> exporter;
    };

    // One open stream, owned by the caller. It holds its pooled connection for as long as
    // it lives: a channel whose request id space is shared with a second, unrelated call
    // would let two conversations answer each other, so the lease rides with the stream
    // instead of being returned after the open.
    // Closing the stream is what feeds the governance layer, not the open: a stream that
    // ran to its end without a failure is a successful use of the node, a peer that went
    // away is a failed one, and a cancel the caller asked for says nothing about either.
    class ClientStream final : public idl::MessageStream {
    public:
        ClientStream(ClientStream&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr)),
              lease_(std::move(other.lease_)),
              stream_(std::move(other.stream_)),
              node_(std::exchange(other.node_, nullptr)),
              node_name_(std::move(other.node_name_)),
              service_(std::move(other.service_)),
              method_(std::move(other.method_)),
              pipeline_(std::exchange(other.pipeline_, nullptr)),
              span_(other.span_) {}
        ClientStream& operator=(ClientStream&& other) noexcept {
            if (this != &other) {
                close();
                owner_ = std::exchange(other.owner_, nullptr);
                lease_ = std::move(other.lease_);
                stream_ = std::move(other.stream_);
                node_ = std::exchange(other.node_, nullptr);
                node_name_ = std::move(other.node_name_);
                service_ = std::move(other.service_);
                method_ = std::move(other.method_);
                pipeline_ = std::exchange(other.pipeline_, nullptr);
                span_ = other.span_;
            }
            return *this;
        }
        ClientStream(const ClientStream&) = delete;
        ClientStream& operator=(const ClientStream&) = delete;

        ~ClientStream() override { close(); }

        Expected<void> send(BufferView payload) override { return stream_.send(payload); }

        Expected<bool> recv(Buffer& out) override { return stream_.recv(out); }

        Expected<void> finish() override { return stream_.finish(); }

        Expected<void> fail(ErrorCode error) override {
            // The caller has no status channel of its own: the only way to tell the server
            // that a caller-side failure ended the conversation is to cancel it.
            (void)error;
            stream_.cancel();
            return make_ok();
        }

        void cancel() { stream_.cancel(); }

        bool valid() const noexcept { return lease_.valid(); }

        std::uint64_t request_id() const noexcept { return stream_.request_id(); }

        // Node the stream was opened on, empty when nothing was dialled.
        const std::string& node_name() const noexcept { return node_name_; }

        // Reports the outcome once and releases the connection. Idempotent, and called by
        // the destructor, so a caller that lets the handle go without finishing it still
        // tells the governance layer and the trace what happened.
        void close() {
            if (owner_ == nullptr) {
                return;
            }
            RpcClient* owner = std::exchange(owner_, nullptr);
            const std::optional<ErrorCode> failure = stream_.failure();
            if (failure.has_value() && is_backend_failure(*failure)) {
                if (node_ != nullptr) {
                    owner->balancer_->report_failure(*node_, now_millis());
                }
                owner->breaker_.on_failure(now_millis());
            } else if (!failure.has_value() && stream_.input_closed()) {
                if (node_ != nullptr) {
                    owner->balancer_->report_success(*node_);
                }
                owner->breaker_.on_success();
            }
            const codec::RpcStatus status =
                failure.has_value() ? codec::to_rpc_status(*failure) : codec::RpcStatus::OK;
            owner->emit_span(pipeline_, span_, service_, method_, status, node_);
        }

    private:
        friend class RpcClient;

        ClientStream(RpcClient* owner, ConnectionLease lease, RpcChannel::Stream stream,
                     BackendNode* node, std::string node_name, std::string service,
                     std::string method, const TracePipeline* pipeline, const trace::Span& span)
            : owner_(owner),
              lease_(std::move(lease)),
              stream_(std::move(stream)),
              node_(node),
              node_name_(std::move(node_name)),
              service_(std::move(service)),
              method_(std::move(method)),
              pipeline_(pipeline),
              span_(span) {}

        RpcClient* owner_ = nullptr;
        // Declared before the stream so the connection outlives the handle that writes on
        // it: the stream's destructor sends its END through the channel this lease owns.
        ConnectionLease lease_;
        RpcChannel::Stream stream_;
        BackendNode* node_ = nullptr;
        std::string node_name_;
        std::string service_;
        std::string method_;
        const TracePipeline* pipeline_ = nullptr;
        trace::Span span_;
    };

    // Opens one stream through the same chain as a unary call: bucket, balancer, pool,
    // breaker, then the channel. The difference is what comes back -- the lease stays with
    // the handle -- and when the outcome is reported: on close, because that is when the
    // stream is over.
    Expected<ClientStream> open_stream(std::string_view service, std::string_view method,
                                       BufferView first = BufferView{},
                                       std::uint32_t timeout_ms = 0,
                                       std::string_view routing_key = {}) {
        (void)apply_registry_deltas();
        const TracePipeline* pipeline = pipeline_.load(std::memory_order_acquire);
        const bool traced = pipeline != nullptr && pipeline->exporter != nullptr;
        const codec::TraceId trace_id = call_trace_id(traced);
        const std::uint64_t span_id = traced ? trace::new_span_id() : 0;
        const trace::Span span = begin_span(pipeline, trace_id, span_id);

        const std::uint64_t now_ms = now_millis();
        if (limiter_enabled_ && !limiter_.try_acquire(now_ms)) {
            // One token per stream, not per message: a caller that opened a stream has
            // already paid the admission cost, and charging every message would turn a
            // long conversation into a bucket drain.
            emit_span(pipeline, span, service, method, codec::RpcStatus::OVERLOADED, nullptr);
            return ErrorCode::OVERLOADED;
        }

        const Expected<BackendNode*> selected = balancer_->select(now_ms, routing_key);
        if (!selected) {
            emit_span(pipeline, span, service, method, codec::to_rpc_status(selected.error()),
                      nullptr);
            return selected.error();
        }
        BackendNode* node = selected.value();

        ConnectionPool* pool = find_pool(node);
        if (pool == nullptr) {
            TINYRPC_LOG_ERROR("backend %s has no channel pool", node->name().c_str());
            emit_span(pipeline, span, service, method, codec::RpcStatus::INTERNAL_ERROR, node);
            return ErrorCode::INTERNAL_ERROR;
        }

        Expected<ConnectionLease> lease = pool->acquire(now_ms);
        if (!lease) {
            balancer_->report_failure(*node, now_ms);
            emit_span(pipeline, span, service, method, codec::to_rpc_status(lease.error()), node);
            return lease.error();
        }

        if (!breaker_.allow(now_ms)) {
            emit_span(pipeline, span, service, method,
                      codec::to_rpc_status(ErrorCode::CIRCUIT_OPEN), node);
            return ErrorCode::CIRCUIT_OPEN;
        }

        RpcChannel* channel = lease->channel();
        if (channel == nullptr) {
            return ErrorCode::INTERNAL_ERROR;
        }
        if (span_id != 0) {
            channel->set_trace_context(trace_id, span_id);
        } else {
            channel->clear_trace_context();
        }

        Expected<RpcChannel::Stream> opened =
            channel->open_stream(service, method, first, timeout_ms);
        if (!opened) {
            if (is_backend_failure(opened.error())) {
                balancer_->report_failure(*node, now_ms);
                breaker_.on_failure(now_ms);
            }
            emit_span(pipeline, span, service, method, codec::to_rpc_status(opened.error()), node);
            return opened.error();
        }
        // The node name is copied rather than read from the node later: a discovery delta
        // may retire the node while the stream is still open, and the span must still be
        // able to name where the stream went.
        return ClientStream(this, std::move(lease.value()), std::move(opened.value()), node,
                            node->name(), std::string(service), std::string(method), pipeline,
                            span);
    }

    // The opener a generated client stub wants: same chain, wrapped in the callback shape
    // idlc emits, so a generated client never has to know RpcClient exists.
    std::function<Expected<std::unique_ptr<idl::MessageStream>>(std::string_view, std::string_view,
                                                                BufferView)>
    stream_opener() {
        return [this](std::string_view service, std::string_view method,
                      BufferView first) -> Expected<std::unique_ptr<idl::MessageStream>> {
            Expected<ClientStream> opened = open_stream(service, method, first);
            if (!opened) {
                return opened.error();
            }
            return std::unique_ptr<idl::MessageStream>(new ClientStream(std::move(opened.value())));
        };
    }

    static std::uint64_t now_millis() noexcept {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch())
                .count());
    }

private:
    // One node of the client's own table: the balancer's node object and the pool that
    // owns its connections. Kept together because a node and its pool are added and
    // retired as one, and because the published table is built from this list.
    struct NodeSlot {
        // Mutable because draining is the client's edit to a node the balancer owns:
        // taking it as const here only pushed a const_cast to every use.
        BackendNode* node = nullptr;
        std::unique_ptr<ConnectionPool> pool;
    };

    // A pool whose node discovery removed. It lives until the last call that was already
    // on it comes back, then it is destroyed -- which closes its idle connections and its
    // sockets rather than leaving them for a node nobody can select.
    struct DrainingPool {
        std::string name;
        std::unique_ptr<ConnectionPool> pool;
    };

    struct PoolSlot {
        const BackendNode* node = nullptr;
        ConnectionPool* pool = nullptr;
    };

    // Immutable snapshot of the node to pool mapping. Published once per
    // add_node() and never mutated afterwards, so readers need no lock.
    struct PoolTable {
        std::vector<PoolSlot> slots;
    };

    codec::TraceId call_trace_id(bool traced) const {
        if (trace_id_.has_value()) {
            return *trace_id_;
        }
        return traced ? trace::new_trace_id() : codec::TraceId{};
    }

    // One attempt: everything from the bucket to the answer. The node it settled on is
    // written back through `node_out` so the caller's span can name it.
    Expected<Buffer> call_once(std::string_view service, std::string_view method,
                               BufferView request, std::uint32_t timeout_ms,
                               const codec::TraceId& trace_id, std::uint64_t span_id,
                               std::string_view routing_key, const BackendNode*& node_out) {
        const std::uint64_t now_ms = now_millis();

        if (limiter_enabled_ && !limiter_.try_acquire(now_ms)) {
            return ErrorCode::OVERLOADED;
        }

        const Expected<BackendNode*> selected = balancer_->select(now_ms, routing_key);
        if (!selected) {
            return selected.error();
        }
        BackendNode* node = selected.value();
        // Reported before the call, so a rejection after the choice still names the node
        // it was meant for.
        node_out = node;

        ConnectionPool* pool = find_pool(node);
        if (pool == nullptr) {
            TINYRPC_LOG_ERROR("backend %s has no channel pool", node->name().c_str());
            return ErrorCode::INTERNAL_ERROR;
        }

        Expected<ConnectionLease> lease = pool->acquire(now_ms);
        if (!lease) {
            // Local capacity, not backend health: shed the node so traffic can
            // spread to its peers, but leave the shared breaker alone.
            balancer_->report_failure(*node, now_ms);
            return lease.error();
        }

        if (!breaker_.allow(now_ms)) {
            return ErrorCode::CIRCUIT_OPEN;
        }

        // The ids ride on the wire so the backend records the same hop this span
        // describes. A pooled channel still holds the context of its previous call, so
        // an untraced attempt clears it rather than inheriting someone else's ids.
        if (RpcChannel* channel = lease->channel(); channel != nullptr) {
            if (span_id != 0) {
                channel->set_trace_context(trace_id, span_id);
            } else {
                channel->clear_trace_context();
            }
        }

        const Expected<Buffer> response = lease->call(service, method, request, timeout_ms);
        if (response) {
            balancer_->report_success(*node);
            breaker_.on_success();
            return response;
        }

        // A rejected request or a missing service/method says nothing about the
        // node's health, so only backend failures feed the balancer and breaker.
        if (is_backend_failure(response.error())) {
            balancer_->report_failure(*node, now_ms);
            breaker_.on_failure(now_ms);
        }
        return response;
    }

    // Inactive unless the snapshot has an exporter, and inactive when the sampler drops
    // the trace. The ids are decided by the caller either way, because the backend's
    // span is derived from them.
    static trace::Span begin_span(const TracePipeline* pipeline, const codec::TraceId& trace_id,
                                  std::uint64_t span_id) {
        if (pipeline == nullptr || pipeline->exporter == nullptr) {
            return trace::Span{};
        }
        const bool sampled =
            pipeline->sampler == nullptr ? true : pipeline->sampler->should_sample(trace_id);
        return trace::Span(trace_id, span_id, sampled);
    }

    // One attempt as the facade saw it. Recorded whatever the outcome was, including
    // the rejections that never reached the wire — a dry bucket or an open breaker is
    // exactly what a client span is wanted for — so the trace and the metrics cannot
    // disagree about a call that failed locally.
    static void export_span(const TracePipeline* pipeline, const trace::Span& span,
                            std::string_view service, std::string_view method,
                            const Expected<Buffer>& result, const BackendNode* node) {
        if (pipeline == nullptr || pipeline->exporter == nullptr || !span.sampled()) {
            return;
        }
        const codec::RpcStatus status =
            result.has_value() ? codec::RpcStatus::OK : codec::to_rpc_status(result.error());
        emit_span(pipeline, span, service, method, status, node);
    }

    // The half both paths share: a stream already knows how it ended, so it hands the
    // status over instead of an Expected.
    static void emit_span(const TracePipeline* pipeline, const trace::Span& span,
                          std::string_view service, std::string_view method,
                          codec::RpcStatus status, const BackendNode* node) {
        if (pipeline == nullptr || pipeline->exporter == nullptr || !span.sampled()) {
            return;
        }
        trace::SpanRecord record = span.record(service, method, status, trace::SpanKind::CLIENT);
        if (node != nullptr) {
            record.peer = node->name();
        }
        pipeline->exporter->export_span(record);
    }

    // Failures that indicate the backend is unhealthy rather than the request
    // being bad. Only these isolate a node or move the breaker.
    static bool is_backend_failure(ErrorCode error) noexcept {
        switch (error) {
            case ErrorCode::SOCKET_ERROR:
            case ErrorCode::CONNECTION_CLOSED:
            case ErrorCode::CONNECTION_TIMEOUT:
            case ErrorCode::IO_ERROR:
            case ErrorCode::DEADLINE_EXCEEDED:
            case ErrorCode::OVERLOADED:
            case ErrorCode::RESOURCE_EXHAUSTED:
            case ErrorCode::INTERNAL_ERROR:
                return true;
            default:
                return false;
        }
    }

    // Registers one host as one node per address it resolves to. A name with a single
    // address keeps the name the caller gave it; a name with several suffixes each node
    // with its address, because "alpha" naming three endpoints would make the metrics and
    // the logs unable to say which one failed.
    // The zone is defaulted rather than required: add_node() spells it out and a registry
    // row may omit it, and an empty zone is never treated as the client's local one.
    Expected<void> add_node_locked(std::string name, const std::string& host, std::uint16_t port,
                                   std::uint32_t weight, std::string zone = {}) {
        const Expected<EndpointSet> resolved = resolver_.resolve(host, port);
        if (!resolved) {
            TINYRPC_LOG_WARN("cannot resolve %s for node %s: %s", host.c_str(), name.c_str(),
                             to_string(resolved.error()).data());
            return resolved.error();
        }
        const EndpointSet& endpoints = resolved.value();
        // getaddrinfo() answers with every family it found, and this transport speaks
        // IPv4 only, so ::1 arrives next to 127.0.0.1 for the same name. Registering it
        // buys nothing and costs a call: the balancer hands it a turn, the connect fails
        // with INVALID_ARGUMENT, and the retry is the only thing that saves the caller.
        std::vector<const Endpoint*> dialable;
        dialable.reserve(endpoints.size());
        for (const Endpoint& endpoint : endpoints) {
            if (can_dial(endpoint.address, endpoint.port)) {
                dialable.push_back(&endpoint);
                continue;
            }
            TINYRPC_LOG_INFO("%s resolved to %s, which this transport cannot dial; skipping it",
                             name.c_str(), endpoint.address.c_str());
        }
        if (dialable.empty()) {
            TINYRPC_LOG_WARN("%s resolved to %zu address(es) and none of them is dialable",
                             name.c_str(), endpoints.size());
            return ErrorCode::NOT_FOUND;
        }
        for (const Endpoint* endpoint : dialable) {
            std::string node_name = name;
            if (dialable.size() > 1) {
                node_name.append("/");
                node_name.append(endpoint->address);
            }
            const Expected<void> added =
                add_resolved_locked(std::move(node_name), *endpoint, weight, zone);
            if (!added) {
                return added;
            }
        }
        publish_table_locked();
        return make_ok();
    }

    Expected<void> add_resolved_locked(std::string name, const Endpoint& endpoint,
                                       std::uint32_t weight, const std::string& zone) {
        const std::size_t index = balancer_->node_count();
        Expected<void> added = balancer_->add_node(
            BackendNode(std::move(name), endpoint.address, endpoint.port, weight, zone));
        if (!added) {
            return added;
        }
        BackendNode* node = balancer_->node_at(index);
        if (node == nullptr) {
            return ErrorCode::INTERNAL_ERROR;
        }
        auto pool = std::make_unique<ConnectionPool>(node->host(), node->port(), options_.pool);
        if (options_.budget != nullptr && !pool->set_budget(options_.budget)) {
            TINYRPC_LOG_WARN("node %s starts without a connection budget", node->name().c_str());
        }
        pools_.push_back(NodeSlot{node, std::move(pool)});
        return make_ok();
    }

    // Weight and zone are the in-place updates a registry delta is allowed to make: host
    // and port arrive as removed + added, because the pool is bound to an address.
    void update_placement_locked(const registry::BackendNodeSpec& spec) {
        for (NodeSlot& slot : pools_) {
            if (!node_answers_to(*slot.node, spec.name)) {
                continue;
            }
            slot.node->set_weight(spec.weight);
            TINYRPC_LOG_INFO("node %s weight is now %u", slot.node->name().c_str(),
                             slot.node->weight());
            if (slot.node->zone() != spec.zone) {
                slot.node->set_zone(spec.zone);
                TINYRPC_LOG_INFO("node %s is now in zone %s", slot.node->name().c_str(),
                                 slot.node->zone().c_str());
            }
        }
    }

    // Removal is a drain, not a drop: the node stops being selectable immediately, its
    // pool stops handing out channels, and the channels already on loan are allowed to
    // finish. The pool is destroyed by prune_draining_locked() once the last one is back.
    void remove_nodes_locked(const std::string& name) {
        for (auto iterator = pools_.begin(); iterator != pools_.end();) {
            if (!node_answers_to(*iterator->node, name)) {
                ++iterator;
                continue;
            }
            BackendNode* node = iterator->node;
            TINYRPC_LOG_INFO("node %s is draining", node->name().c_str());
            node->mark_draining();
            iterator->pool->begin_drain();
            draining_.push_back(DrainingPool{node->name(), std::move(iterator->pool)});
            // The node object outlives its slot: tables published before this moment still
            // point at it.
            balancer_->retire(node);
            iterator = pools_.erase(iterator);
        }
    }

    void prune_draining_locked() {
        for (auto iterator = draining_.begin(); iterator != draining_.end();) {
            if (iterator->pool->live_count() == 0) {
                TINYRPC_LOG_INFO("node %s drained, its pool is gone", iterator->name.c_str());
                iterator = draining_.erase(iterator);
            } else {
                ++iterator;
            }
        }
    }

    // A registry names a node the way it was configured, and a multi-address name is
    // registered as `<name>/<address>`, so a delta for the configured name has to match
    // its addresses too.
    static bool node_answers_to(const BackendNode& node, std::string_view name) {
        const std::string& node_name = node.name();
        if (node_name == name) {
            return true;
        }
        return node_name.size() > name.size() && node_name[name.size()] == '/' &&
               node_name.compare(0, name.size(), name) == 0;
    }

    ConnectionPool* find_pool(const BackendNode* node) const noexcept {
        const PoolTable* table = table_.load(std::memory_order_acquire);
        if (table == nullptr) {
            return nullptr;
        }
        for (const PoolSlot& slot : table->slots) {
            if (slot.node == node) {
                return slot.pool;
            }
        }
        return nullptr;
    }

    // Rebuilds and publishes the mapping. The caller holds mutex_; superseded
    // tables are kept alive so a reader that loaded one last can finish with it.
    void publish_table_locked() {
        auto table = std::make_unique<PoolTable>();
        table->slots.reserve(pools_.size());
        for (const NodeSlot& slot : pools_) {
            table->slots.push_back(PoolSlot{slot.node, slot.pool.get()});
        }
        const PoolTable* published = table.get();
        retired_.push_back(std::move(table));
        table_.store(published, std::memory_order_release);
    }

    // Builds the strategy named in the options. Health isolation is shared by
    // every strategy because they all derive from LoadBalancer.
    static std::unique_ptr<LoadBalancer> make_balancer(const Options& options) {
        std::unique_ptr<LoadBalancer> balancer;
        switch (options.strategy) {
            case LoadBalanceStrategy::Random:
                balancer = std::make_unique<governance::RandomLoadBalancer>(options.random_seed,
                                                                            options.health);
                break;
            case LoadBalanceStrategy::WeightedRoundRobin:
                balancer =
                    std::make_unique<governance::WeightedRoundRobinLoadBalancer>(options.health);
                break;
            case LoadBalanceStrategy::ConsistentHash:
                balancer = std::make_unique<governance::ConsistentHashLoadBalancer>(options.health);
                break;
            case LoadBalanceStrategy::RoundRobin:
            default:
                balancer = std::make_unique<governance::RoundRobinLoadBalancer>(options.health);
                break;
        }
        // The zone preference belongs to the client, not to a strategy: setting it on the way
        // out is what keeps one code path from learning about it and four from forgetting it.
        balancer->set_zone_policy(options.zone);
        return balancer;
    }

    Options options_;
    // Owned through the base pointer so the strategy is a runtime choice, not a
    // fixed type baked into the facade.
    std::unique_ptr<LoadBalancer> balancer_;
    CircuitBreaker breaker_;
    TokenBucketRateLimiter limiter_;
    bool limiter_enabled_ = false;

    mutable std::mutex mutex_;
    std::vector<NodeSlot> pools_;
    std::vector<DrainingPool> draining_;
    std::vector<std::unique_ptr<PoolTable>> retired_;
    std::atomic<const PoolTable*> table_{nullptr};

    // Name resolution, shared by add_node() and by a delta that carries a name.
    Resolver resolver_;
    // The discovery input, if one was attached, and the bounded queue its watch callback
    // writes into. Both are control-plane only: the call path touches the queue and never
    // the registry.
    std::unique_ptr<registry::Registry> registry_;
    std::shared_ptr<MpscQueue<registry::RegistryDelta>> deltas_;
    registry::Subscription subscription_;

    std::vector<std::unique_ptr<TracePipeline>> retired_pipelines_;
    std::atomic<const TracePipeline*> pipeline_{nullptr};
    // Trace id stamped on every attempt. Unset means the facade mints one when it traces
    // and sends nothing when it does not.
    std::optional<codec::TraceId> trace_id_;
};

}  // namespace tinyrpc::rpc

#endif  // TINYRPC_RPC_RPC_CLIENT_HPP
