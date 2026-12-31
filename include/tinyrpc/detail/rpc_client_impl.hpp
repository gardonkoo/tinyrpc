// Implementation of RpcClient and its ClientStream handle.
//
// The public header declares the surface and owns a pointer to RpcClientCore;
// the resolver, registry, MPSC queue and span export machinery lives here,
// compiled once by src/rpc/rpc_client.cpp for the archive build and inlined in
// header-only mode.
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/detail/core_inline.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/governance/circuit_breaker.hpp"
#include "tinyrpc/governance/load_balancer.hpp"
#include "tinyrpc/governance/rate_limiter.hpp"
#include "tinyrpc/idl/message_stream.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/resolver.hpp"
#include "tinyrpc/registry/registry.hpp"
#include "tinyrpc/rpc/connection_pool.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/rpc/rpc_client.hpp"
#include "tinyrpc/trace/context.hpp"
#include "tinyrpc/trace/exporter.hpp"
#include "tinyrpc/trace/sampler.hpp"
#include "tinyrpc/trace/span.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/internal/mpsc_queue.hpp"

// The body is compiled once by the archive unit and inlined in header-only mode;
// the macro is what makes the same text legal in both modes.
// NOLINTBEGIN(misc-definitions-in-headers)
namespace tinyrpc::rpc {

namespace detail {
class RpcClientCore;
}

struct RpcClient::ClientStream::Impl {
    // A reference, not a bare pointer: a caller may keep the handle after the client went away,
    // and the core owns the lease, the stream and the attempt guard this handle settles on close.
    std::shared_ptr<detail::RpcClientCore> owner;
    // Declared before the stream so the connection outlives the handle that writes on
    // it: the stream's destructor sends its END through the channel this lease owns.
    ConnectionLease lease;
    RpcChannel::Stream stream;
    RpcClient::BackendNode* node = nullptr;
    // The attempt this stream is still inside, as the balancer counts it. Settled by close(),
    // because that is when the outcome is known; until then the node is honestly busy.
    ::tinyrpc::governance::AttemptGuard attempt;
    std::string node_name;
    std::string service;
    std::string method;
    const RpcClient::TracePipeline* pipeline = nullptr;
    trace::Span span;

    Impl(std::shared_ptr<detail::RpcClientCore> owner_, ConnectionLease lease_,
         RpcChannel::Stream stream_, RpcClient::BackendNode* node_,
         ::tinyrpc::governance::AttemptGuard attempt_, std::string node_name_, std::string service_,
         std::string method_, const RpcClient::TracePipeline* pipeline_, const trace::Span& span_)
        : owner(std::move(owner_)),
          lease(std::move(lease_)),
          stream(std::move(stream_)),
          node(node_),
          attempt(std::move(attempt_)),
          node_name(std::move(node_name_)),
          service(std::move(service_)),
          method(std::move(method_)),
          pipeline(pipeline_),
          span(span_) {}
};

namespace detail {

// Shared, because a stream handle and an async collector both outlive the facade call that
// produced them and both reach into the core: the breaker, the balancer, the pools.
class RpcClientCore : public std::enable_shared_from_this<RpcClientCore> {
public:
    using Clock = RpcClient::Clock;
    using BackendNode = RpcClient::BackendNode;
    using CircuitBreaker = RpcClient::CircuitBreaker;
    using LoadBalancer = RpcClient::LoadBalancer;
    using Options = RpcClient::Options;
    using TokenBucketRateLimiter = RpcClient::TokenBucketRateLimiter;
    using TracePipeline = RpcClient::TracePipeline;
    using ClientStream = RpcClient::ClientStream;
    friend class RpcClient::ClientStream;

    explicit RpcClientCore(Options options = Options{})
        : options_(std::move(options)),
          balancer_(make_balancer(options_)),
          breaker_(options_.breaker),
          limiter_(options_.rate_per_second, options_.burst_capacity),
          limiter_enabled_(options_.rate_per_second > 0.0 && options_.burst_capacity > 0.0),
          retry_(options_.retry),
          retry_budget_(std::move(options_.retry_budget)) {
        // A client that names no ceiling joins the process one, so that the sum of the
        // channels every client in this process holds stays bounded. An explicit budget wins,
        // and saying no leaves the per node cap as the only limit.
        if (options_.budget == nullptr && options_.use_shared_budget) {
            options_.budget = shared_connection_budget();
        }
    }

    RpcClientCore(const RpcClientCore&) = delete;
    RpcClientCore& operator=(const RpcClientCore&) = delete;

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
        auto queue =
            std::make_shared<::tinyrpc::util::internal::MpscQueue<registry::RegistryDelta>>(
                REGISTRY_DELTA_QUEUE_MAX);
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
            live += slot.shared->live_count();
        }
        for (const DrainingPool& pool : draining_) {
            live += pool.pool->live_count();
            live += pool.shared->live_count();
        }
        return live;
    }

    std::size_t draining_node_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return draining_.size();
    }

    // The ceiling this client charges against. Read from the options that were resolved at
    // construction, so it answers the same for the life of the client even though the pools
    // are created one add_node() at a time.
    std::shared_ptr<ConnectionBudget> connection_budget() const { return options_.budget; }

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
                          std::uint32_t timeout_ms = 0, std::string_view routing_key = {},
                          const CallOptions& options = {}) {
        // Registry changes are applied here so a caller that only calls never has to poll.
        // The work is bounded, and resolution happens on this thread, which is not a
        // reactor.
        (void)apply_registry_deltas();
        if (!check_call_options(options)) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        // The pipeline is read once per call and carried through it: a reconfiguration
        // in flight then cannot start a span one way and export it another. The snapshot
        // stays alive because superseded ones are retired rather than freed.
        const TracePipeline* pipeline = pipeline_.load(std::memory_order_acquire);
        const bool traced = pipeline != nullptr && pipeline->exporter != nullptr;
        const codec::TraceId trace_id = call_trace_id(traced);

        // The caller's timeout bounds the call, not each attempt. Three attempts that each spent
        // the whole timeout would be a call three times as long as the caller asked for, so what
        // an attempt gets is what is left of the budget -- which also makes the backoff above it
        // answer to the same clock.
        const std::uint32_t call_budget_ms =
            timeout_ms == 0 ? options_.pool.request_timeout_ms : timeout_ms;
        const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(call_budget_ms);
        const bool declared_repeatable = options.repeatable || options.idempotency_key.has_value();

        std::optional<ErrorCode> reached_node_error;
        std::chrono::milliseconds ceiling = retry_.initial_backoff;
        for (std::uint32_t attempt_number = 1;; ++attempt_number) {
            const BackendNode* node = nullptr;
            AttemptReport report;
            Expected<Buffer> result =
                one_attempt(service, method, request, attempt_budget(deadline, call_budget_ms),
                            pipeline, trace_id, traced, routing_key, options, node, report);
            if (result) {
                if (retry_budget_) {
                    retry_budget_->record_success();
                }
                return result;
            }
            if (!repeat_after(attempt_number, declared_repeatable, node != nullptr, report, result,
                              reached_node_error)) {
                return result;
            }
            if (retry_budget_ && !retry_budget_->try_acquire()) {
                // A repeat nobody paid for is the reason this call ends on the error the
                // policy meant to hide, and the scrape counts it as such.
                retry_budget_refusals_.fetch_add(1, std::memory_order_relaxed);
                return result;
            }
            const std::chrono::milliseconds pause =
                pause_before_retry(ceiling, report.server_hint_ms);
            if (retry_.wait == WaitMode::sleep && pause.count() > 0) {
                // A pause that does not fit in what is left of the caller's budget is not a
                // retry, it is the same failure reported later.
                if (!pause_fits(deadline, pause)) {
                    return result;
                }
                if (::tinyrpc::util::internal::blocking_forbidden()) {
                    TINYRPC_LOG_DEBUG("repeating without a wait: this thread must not block");
                } else {
                    retry_hooks_.sleep(pause);
                }
            }
            const auto grown = static_cast<std::int64_t>(ceiling.count()) * retry_.multiplier;
            ceiling = std::chrono::milliseconds(
                std::min<std::int64_t>(grown, retry_.max_backoff.count()));
        }
    }

    // One attempt and the span that records it, from a fresh id to the exported record. Both
    // paths come through here -- the loop above and the collector of an asynchronous call --
    // so a repeat is the same work whichever way the caller asked for it. The node pointer is
    // used as soon as the attempt returns and never held, the discipline call_once keeps.
    Expected<Buffer> one_attempt(std::string_view service, std::string_view method,
                                 BufferView request, std::uint32_t budget_ms,
                                 const TracePipeline* pipeline, const codec::TraceId& trace_id,
                                 bool traced, std::string_view routing_key,
                                 const CallOptions& options, const BackendNode*& node,
                                 AttemptReport& report) {
        // A fresh span id per attempt, never taken from the context: a caller that retries a
        // failed call then shows up as several attempts under one trace instead of one span
        // that hides where the time went.
        const std::uint64_t span_id = traced ? trace::new_span_id() : 0;
        const trace::Span span = begin_span(pipeline, trace_id, span_id);
        node = nullptr;
        Expected<Buffer> result = call_once(service, method, request, budget_ms, trace_id, span_id,
                                            routing_key, options, node, &report);
        export_span(pipeline, span, service, method, result, node);
        return result;
    }

    // Whether another node is worth trying, and what the caller sees if it is not -- written
    // back into `result`, because the two answers differ.
    bool repeat_after(std::uint32_t attempt_number, bool declared_repeatable, bool reached_a_node,
                      const AttemptReport& report, Expected<Buffer>& result,
                      std::optional<ErrorCode>& reached_node_error) const {
        // The line a repeat must not cross blind, decided on what this attempt did. Nothing
        // was written, so the peer cannot have run anything: a failure that blames the backend
        // is free to repeat, which is what makes a dial that failed or a node with no local
        // capacity worth another node. Once the frame is on the wire the failure may be the
        // peer's answer already being spent, and only a call that said a repeat was safe may
        // send it again -- the caller is the only one that knows what a second run would cost.
        const bool may_repeat =
            attempt_number < retry_.max_attempts &&
            (report.frame_written ? declared_repeatable && is_retryable(result.error())
                                  : worth_another_node(result.error()));
        const bool refused_here = !report.frame_written && !is_backend_failure(result.error());
        if (refused_here && reached_node_error.has_value()) {
            result = Expected<Buffer>(*reached_node_error);
        } else if (!refused_here && reached_a_node) {
            reached_node_error = result.error();
        }
        return may_repeat;
    }

    // The same attempt the synchronous call makes, split at the point where the frame is on
    // the wire. Everything up to that point -- the bucket, the choice of node, the lease, the
    // breaker, the ids on the wire -- runs here, on the caller's thread, so a refusal is a
    // refusal the caller sees and not something buried in a deferred wait. What is deferred is
    // the answer, the verdict it carries for the balancer and the breaker, and the span record.
    //
    // A repeat is deferred with the answer, and for the same reason: an attempt cannot be
    // repeated before it failed, and waiting for that failure here would make call_async a
    // blocking call. So the collector runs the attempts the first one earned, through the same
    // decision, the same budget and the same pause as the synchronous loop. It reads the request
    // again, which is why a facade that may repeat keeps its own copy of the request bytes for
    // the life of the future; with max_attempts = 1 nothing is copied and the caller's buffer is
    // free the moment this returns, as it always was.
    //
    // The connection is borrowed from the shared pool and held by the future until the answer
    // for its request id has been read: the channel keys answers by id, so a second call on the
    // same connection is not a second conversation, it is another id in the same table. Nothing
    // is written twice and nothing is read by the wrong caller -- the pool's own reference is
    // what keeps the channel warm between calls.
    std::future<Expected<Buffer>> call_async(std::string_view service, std::string_view method,
                                             BufferView request, std::uint32_t timeout_ms,
                                             std::string_view routing_key,
                                             const CallOptions& options = {}) {
        (void)apply_registry_deltas();
        if (!check_call_options(options)) {
            return ready_future(ErrorCode::INVALID_ARGUMENT);
        }
        const TracePipeline* pipeline = pipeline_.load(std::memory_order_acquire);
        const bool traced = pipeline != nullptr && pipeline->exporter != nullptr;
        const codec::TraceId trace_id = call_trace_id(traced);
        const std::uint64_t span_id = traced ? trace::new_span_id() : 0;
        const trace::Span span = begin_span(pipeline, trace_id, span_id);
        // The same two decisions the synchronous path makes, for the same reasons: the caller's
        // timeout bounds the call rather than each attempt, and a repeat after the frame went
        // out is the caller's to license.
        const std::uint32_t call_budget_ms =
            timeout_ms == 0 ? options_.pool.request_timeout_ms : timeout_ms;
        const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(call_budget_ms);
        const bool declared_repeatable = options.repeatable || options.idempotency_key.has_value();

        const std::uint64_t now_ms = now_millis();
        // The first try happens here, not in the collector, so it is counted here: a
        // future nobody reads still made its attempt, and the repeats it earned were
        // never paid for.
        attempts_.fetch_add(1, std::memory_order_relaxed);
        if (limiter_enabled_ && !limiter_.try_acquire(now_ms)) {
            export_span(pipeline, span, service, method, Expected<Buffer>(ErrorCode::OVERLOADED),
                        nullptr);
            return ready_future(ErrorCode::OVERLOADED);
        }
        const Expected<BackendNode*> selected = balancer_->select(now_ms, routing_key);
        if (!selected) {
            export_span(pipeline, span, service, method, Expected<Buffer>(selected.error()),
                        nullptr);
            return ready_future(selected.error());
        }
        BackendNode* node = selected.value();
        const std::string node_name = node->name();
        governance::AttemptGuard attempt(balancer_.get(), node);
        SharedChannelPool* pool = find_shared_pool(node);
        if (pool == nullptr) {
            TINYRPC_LOG_ERROR("backend %s has no shared channel pool", node_name.c_str());
            export_span(pipeline, span, service, method,
                        Expected<Buffer>(ErrorCode::INTERNAL_ERROR), node);
            return ready_future(ErrorCode::INTERNAL_ERROR);
        }
        Expected<SharedChannelPool::Loan> borrowed = pool->acquire(now_ms);
        if (!borrowed) {
            attempt.fail(now_ms);
            export_span(pipeline, span, service, method, Expected<Buffer>(borrowed.error()), node);
            return ready_future(borrowed.error());
        }
        if (!breaker_.allow(now_ms)) {
            export_span(pipeline, span, service, method, Expected<Buffer>(ErrorCode::CIRCUIT_OPEN),
                        node);
            return ready_future(ErrorCode::CIRCUIT_OPEN);
        }
        // The loan is the slot this call reserved, and the channel's handle: it rides into
        // the collector so the slot is held for as long as the attempt is out.
        SharedChannelPool::Loan channel = std::move(borrowed.value());

        // The request as the repeats will find it. An attempt that repeats resubmits these bytes,
        // so a facade that may repeat owns them rather than pointing into the caller's buffer,
        // which today is free as soon as this returns.
        Buffer held;
        if (retry_.max_attempts > 1) {
            held = Buffer(request);
        }
        const BufferView repeatable_request = retry_.max_attempts > 1 ? held.view() : request;

        // One report, filled by the submit below and read by the collector: the write happens
        // before this future exists, so the object has to outlive both halves.
        auto first_report = std::make_shared<AttemptReport>();
        std::future<Expected<Buffer>> inner =
            channel->call_async(service, method, request, attempt_budget(deadline, call_budget_ms),
                                carry_metadata(options, trace_id, span_id), first_report.get());
        // The names are copied and the node pointer is dropped for the same reason the lease
        // is kept: the lambda runs when somebody collects, which may be long after the node
        // table changed.
        const std::string service_name(service);
        const std::string method_name(method);
        const std::string routing_key_copy(routing_key);
        return std::async(
            std::launch::deferred,
            // `keep_alive` is the core, not just this: the body below reads the breaker, the
            // retry policy and the backoff, and the future may be read after the client that
            // started it is gone. Capturing the reference is what makes that safe.
            [this, keep_alive = shared_from_this(), pipeline, trace_id, traced, span, node_name,
             service_name, method_name, routing_key_copy, options, deadline, call_budget_ms,
             declared_repeatable, held = std::move(held), repeatable_request, first_report,
             attempt = std::move(attempt), channel = std::move(channel),
             inner = std::move(inner)]() mutable -> Expected<Buffer> {
                (void)keep_alive;
                // Held until the answer is in: the slot is this call's while the attempt
                // is out, and the entry is not the pool's to drop while a call rides it.
                (void)channel;
                (void)held;
                Expected<Buffer> result = inner.get();
                // The answer is here, so another call may take the slot. The channel
                // object stays alive through the handle captured beside it.
                channel.reset();
                if (result) {
                    attempt.succeed();
                    breaker_.on_success();
                    if (retry_budget_) {
                        retry_budget_->record_success();
                    }
                } else if (is_backend_failure(result.error())) {
                    attempt.fail(now_millis());
                    breaker_.on_failure(now_millis());
                }
                export_span_record(pipeline, span, service_name, method_name, result, node_name);
                if (result) {
                    return result;
                }

                // What the first attempt earned, decided here because only now is there an
                // answer to decide on. Its report says whether the frame went out; a node was
                // reached if one was named, which is what the sticky rule below needs and what
                // the pointer must not be used for.
                std::optional<ErrorCode> reached_node_error;
                AttemptReport report = *first_report;
                bool reached_a_node = !node_name.empty();
                std::chrono::milliseconds ceiling = retry_.initial_backoff;
                for (std::uint32_t attempt_number = 1;; ++attempt_number) {
                    if (!repeat_after(attempt_number, declared_repeatable, reached_a_node, report,
                                      result, reached_node_error)) {
                        return result;
                    }
                    if (retry_budget_ && !retry_budget_->try_acquire()) {
                        retry_budget_refusals_.fetch_add(1, std::memory_order_relaxed);
                        return result;
                    }
                    const std::chrono::milliseconds pause =
                        pause_before_retry(ceiling, report.server_hint_ms);
                    if (retry_.wait == WaitMode::sleep && pause.count() > 0) {
                        if (!pause_fits(deadline, pause)) {
                            return result;
                        }
                        if (::tinyrpc::util::internal::blocking_forbidden()) {
                            TINYRPC_LOG_DEBUG(
                                "repeating without a wait: this thread must not block");
                        } else {
                            retry_hooks_.sleep(pause);
                        }
                    }
                    const auto grown =
                        static_cast<std::int64_t>(ceiling.count()) * retry_.multiplier;
                    ceiling = std::chrono::milliseconds(
                        std::min<std::int64_t>(grown, retry_.max_backoff.count()));

                    const BackendNode* node = nullptr;
                    AttemptReport next;
                    result = one_attempt(service_name, method_name, repeatable_request,
                                         attempt_budget(deadline, call_budget_ms), pipeline,
                                         trace_id, traced, routing_key_copy, options, node, next);
                    report = next;
                    reached_a_node = node != nullptr;
                    if (result) {
                        if (retry_budget_) {
                            retry_budget_->record_success();
                        }
                        return result;
                    }
                }
            });
    }

    // Whether a failure that never reached a node is worth another one. Only the failures that
    // blame a backend are; OVERLOADED is excluded because before the wire it can only be this
    // facade's own bucket, which does not refill between two attempts of the same call, and a
    // caller's own refusal is not something a repeat can fix. Once the frame is written the
    // question is a different one, asked at the call site.
    static bool worth_another_node(ErrorCode error) noexcept {
        return is_backend_failure(error) && error != ErrorCode::OVERLOADED;
    }

    // What one attempt gets of what is left of the caller's budget, and never zero: a zero
    // timeout means "the default" to the channel, so a budget that ran out has to be one
    // millisecond rather than a different meaning.
    static std::uint32_t attempt_budget(Clock::time_point deadline, std::uint32_t call_budget_ms) {
        const auto left =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (left <= 0) {
            return 1;
        }
        return static_cast<std::uint32_t>(std::min<std::int64_t>(left, call_budget_ms));
    }

    static bool pause_fits(Clock::time_point deadline, std::chrono::milliseconds pause) {
        return Clock::now() + pause < deadline;
    }

    // How long to wait before repeating. The facade's own backoff is the shape it was configured
    // with; a peer that refused on capacity knows when its capacity comes back, and the answer
    // says so -- that wait is a floor under the backoff, not a replacement for it, because a
    // caller's schedule may already be the longer of the two. A wait that does not fit in the
    // budget is left to the pause_fits check at the call site.
    std::chrono::milliseconds pause_before_retry(std::chrono::milliseconds ceiling,
                                                 std::uint32_t server_hint_ms) const {
        const std::chrono::milliseconds backoff = retry_hooks_.backoff(ceiling);
        if (server_hint_ms == 0) {
            return backoff;
        }
        return std::max(backoff, std::chrono::milliseconds(server_hint_ms));
    }

    // Whether a call declared enough for the facade to repeat it, and a key of the width the
    // codec will accept. Checked before the call spends anything: a refusal here is the caller's
    // mistake, not the backend's, so it must not look like an attempt on a node.
    static bool check_call_options(const CallOptions& options) noexcept {
        return !options.idempotency_key.has_value() ||
               options.idempotency_key->size() == codec::RPC_METADATA_IDEMPOTENCY_KEY_SIZE;
    }

    // What travels to the channel besides the request: the fields the channel does not own. The
    // deadline and the trace pair are its own, so nothing here can shorten or lengthen a call.
    // What one attempt tells the channel about itself. The ids travel here rather than on
    // the channel because the channel is shared: a member written per call is one caller's
    // trace stamped on another caller's request the moment two calls overlap.
    static codec::FrameMetadata carry_metadata(const CallOptions& options,
                                               const codec::TraceId& trace_id,
                                               std::uint64_t span_id) {
        codec::FrameMetadata carry;
        if (options.idempotency_key.has_value()) {
            carry.idempotency_key = options.idempotency_key;
        }
        if (trace_id != codec::TraceId{}) {
            carry.trace_id = trace_id;
        }
        if (span_id != 0) {
            carry.span_id = span_id;
        }
        return carry;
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

    // What the retry path did, as deltas for a scrape. The counters are absolute here
    // because the call path only bumps an atomic, and the registry is whatever the
    // caller scrapes with: the last published totals are kept so a second scrape adds
    // only the increments since the first.
    void publish_metrics(metrics::Registry& registry) const {
        const std::uint64_t attempts = attempts_.load(std::memory_order_relaxed);
        const std::uint64_t seen_attempts =
            published_attempts_.exchange(attempts, std::memory_order_relaxed);
        if (attempts != seen_attempts) {
            (void)registry.add_counter("tinyrpc_rpc_client_attempts_total",
                                       "Attempts a client started, first try included",
                                       attempts - seen_attempts);
        }
        const std::uint64_t refusals = retry_budget_refusals_.load(std::memory_order_relaxed);
        const std::uint64_t seen_refusals =
            published_retry_budget_refusals_.exchange(refusals, std::memory_order_relaxed);
        if (refusals != seen_refusals) {
            (void)registry.add_counter("tinyrpc_rpc_client_retry_budget_exhausted_total",
                                       "Repeats a drained retry budget refused",
                                       refusals - seen_refusals);
        }
        // The ceiling is the process', so one total cannot say which node spent it. Each node's
        // pools count what the budget refused them, and the delta since the last scrape goes out
        // labelled with the name the caller used for that node. The pools are read under the
        // client lock and the registry is written after it: a scrape is control plane and has no
        // business holding the table lock across a registry call.
        std::vector<std::pair<std::string, std::uint64_t>> per_node;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            per_node.reserve(pools_.size());
            for (const NodeSlot& slot : pools_) {
                if (slot.node == nullptr) {
                    continue;
                }
                std::uint64_t count = slot.pool == nullptr ? 0 : slot.pool->budget_refusals();
                if (slot.shared != nullptr) {
                    count += slot.shared->budget_refusals();
                }
                per_node.emplace_back(slot.node->name(), count);
            }
        }
        std::lock_guard<std::mutex> published_lock(published_budget_mutex_);
        std::map<std::string, std::uint64_t> next;
        for (const std::pair<std::string, std::uint64_t>& node_refusals : per_node) {
            const auto seen = published_budget_refusals_.find(node_refusals.first);
            const std::uint64_t already =
                seen == published_budget_refusals_.end() ? 0 : seen->second;
            if (node_refusals.second > already) {
                (void)registry.add_counter(
                    "tinyrpc_rpc_client_connection_budget_refused_total",
                    "Channels refused because the shared connection budget was spent",
                    {{"node", node_refusals.first}}, node_refusals.second - already);
            }
            next.emplace(node_refusals.first,
                         already > node_refusals.second ? already : node_refusals.second);
        }
        // A node that left takes its baseline with it. A name that comes back is a new pool that
        // starts at zero, which is what the first reading of it would say anyway, so keeping the
        // old number would only silence that first reading.
        published_budget_refusals_ = std::move(next);
    }

    // Immutable snapshot of the tracing configuration, published once per
    // set_trace_pipeline() and retired rather than freed, so a call or a stream that holds
    // the old one keeps a live object until it is done with it. Public only because the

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
        // The attempt opened by the selection rides with the stream, which is the only thing
        // that knows how the conversation ended; every refusal below closes it first.
        governance::AttemptGuard attempt(balancer_.get(), node);

        ConnectionPool* pool = find_pool(node);
        if (pool == nullptr) {
            TINYRPC_LOG_ERROR("backend %s has no channel pool", node->name().c_str());
            emit_span(pipeline, span, service, method, codec::RpcStatus::INTERNAL_ERROR, node);
            return ErrorCode::INTERNAL_ERROR;
        }

        Expected<ConnectionLease> lease = pool->acquire(now_ms);
        if (!lease) {
            attempt.fail(now_ms);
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
                attempt.fail(now_ms);
                breaker_.on_failure(now_ms);
            }
            emit_span(pipeline, span, service, method, codec::to_rpc_status(opened.error()), node);
            return opened.error();
        }
        // The node name is copied rather than read from the node later: a discovery delta
        // may retire the node while the stream is still open, and the span must still be
        // able to name where the stream went.
        return ClientStream(std::make_unique<ClientStream::Impl>(
            shared_from_this(), std::move(lease.value()), std::move(opened.value()), node,
            std::move(attempt), node->name(), std::string(service), std::string(method), pipeline,
            span));
    }

    // The opener a generated client stub wants: same chain, wrapped in the callback shape
    // idlc emits, so a generated client never has to know RpcClient exists.
    std::function<Expected<std::unique_ptr<idl::MessageStream>>(std::string_view, std::string_view,
                                                                BufferView)>
    stream_opener() {
        // The opener is kept by a generated stub, which may outlive this client: holding the core
        // rather than a bare this is what keeps the chain underneath it alive.
        return [core = shared_from_this()](
                   std::string_view service, std::string_view method,
                   BufferView first) -> Expected<std::unique_ptr<idl::MessageStream>> {
            Expected<ClientStream> opened = core->open_stream(service, method, first);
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
        // Streams lease a connection and keep it for the life of the conversation, so a
        // stream never shares a request id space with an unrelated call.
        std::unique_ptr<ConnectionPool> pool;
        // Unary calls share these: the channel already answers by request id, so a second
        // call on the same connection costs nothing and saves a socket.
        std::unique_ptr<SharedChannelPool> shared;
    };

    // A pool whose node discovery removed. It lives until the last call that was already
    // on it comes back, then it is destroyed -- which closes its idle connections and its
    // sockets rather than leaving them for a node nobody can select.
    struct DrainingPool {
        std::string name;
        std::unique_ptr<ConnectionPool> pool;
        std::unique_ptr<SharedChannelPool> shared;
    };

    struct PoolSlot {
        const BackendNode* node = nullptr;
        ConnectionPool* pool = nullptr;
        SharedChannelPool* shared = nullptr;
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
                               std::string_view routing_key, const CallOptions& options,
                               const BackendNode*& node_out, AttemptReport* report) {
        const std::uint64_t now_ms = now_millis();
        // Counted where the pass starts, before the bucket can refuse it: an attempt is
        // one run of the chain, whatever answer it ends on.
        attempts_.fetch_add(1, std::memory_order_relaxed);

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
        // The selection opened an attempt on this node. The guard is what closes it on every
        // way out below -- including the ones that never reach the wire -- so a refused call
        // cannot leave the node looking busy to a strategy that places by load.
        governance::AttemptGuard attempt(balancer_.get(), node);

        SharedChannelPool* pool = find_shared_pool(node);
        if (pool == nullptr) {
            TINYRPC_LOG_ERROR("backend %s has no shared channel pool", node->name().c_str());
            return ErrorCode::INTERNAL_ERROR;
        }

        Expected<SharedChannelPool::Loan> borrowed = pool->acquire(now_ms);
        if (!borrowed) {
            // Local capacity, not backend health: shed the node so traffic can
            // spread to its peers, but leave the shared breaker alone.
            attempt.fail(now_ms);
            return borrowed.error();
        }

        if (!breaker_.allow(now_ms)) {
            return ErrorCode::CIRCUIT_OPEN;
        }

        RpcChannel* channel = borrowed.value().get();
        // The ids ride on the wire so the backend records the same hop this span
        // describes, and they ride with the request: this channel is shared with every
        // other call in flight, so nothing about one call is left on it.
        const Expected<Buffer> response =
            channel->call(service, method, request, timeout_ms,
                          carry_metadata(options, trace_id, span_id), report);
        if (response) {
            attempt.succeed();
            breaker_.on_success();
            return response;
        }

        // A rejected request or a missing service/method says nothing about the
        // node's health, so only backend failures feed the balancer and breaker; anything
        // else leaves the guard to close the count without a verdict.
        if (is_backend_failure(response.error())) {
            attempt.fail(now_ms);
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
        // Same rule as the channel: the context this thread is inside is the parent of the
        // attempt, and a call that starts a trace has none.
        return trace::Span(trace_id, span_id, trace::parent_span_for(trace_id), sampled);
    }

    // One attempt as the facade saw it. Recorded whatever the outcome was, including
    // the rejections that never reached the wire — a dry bucket or an open breaker is
    // exactly what a client span is wanted for — so the trace and the metrics cannot
    // disagree about a call that failed locally.
    static void export_span(const TracePipeline* pipeline, const trace::Span& span,
                            std::string_view service, std::string_view method,
                            const Expected<Buffer>& result, const BackendNode* node) {
        export_span_record(pipeline, span, service, method, result,
                           node != nullptr ? node->name() : std::string_view{});
    }

    static void export_span_record(const TracePipeline* pipeline, const trace::Span& span,
                                   std::string_view service, std::string_view method,
                                   const Expected<Buffer>& result, std::string_view peer) {
        if (pipeline == nullptr || pipeline->exporter == nullptr || !span.sampled()) {
            return;
        }
        const codec::RpcStatus status =
            result.has_value() ? codec::RpcStatus::OK : codec::to_rpc_status(result.error());
        emit_span_record(pipeline, span, service, method, status, peer);
    }

    static std::future<Expected<Buffer>> ready_future(ErrorCode error) {
        std::promise<Expected<Buffer>> promise;
        promise.set_value(Expected<Buffer>(error));
        return promise.get_future();
    }

    // The half both paths share: a stream already knows how it ended, so it hands the
    // status over instead of an Expected.
    static void emit_span(const TracePipeline* pipeline, const trace::Span& span,
                          std::string_view service, std::string_view method,
                          codec::RpcStatus status, const BackendNode* node) {
        emit_span_record(pipeline, span, service, method, status,
                         node != nullptr ? node->name() : std::string_view{});
    }

    // The peer as a name rather than as the node object: an asynchronous attempt outlives the
    // moment the node was chosen, and a registry delta may retire that node before the answer
    // lands, which is why nothing on the asynchronous path keeps the pointer.
    static void emit_span_record(const TracePipeline* pipeline, const trace::Span& span,
                                 std::string_view service, std::string_view method,
                                 codec::RpcStatus status, std::string_view peer) {
        if (pipeline == nullptr || pipeline->exporter == nullptr || !span.sampled()) {
            return;
        }
        trace::SpanRecord record = span.record(service, method, status, trace::SpanKind::CLIENT);
        if (!peer.empty()) {
            record.peer = std::string(peer);
        }
        pipeline->exporter->export_span(record);
    }

    // Failures that indicate the backend is unhealthy rather than the request
    // being bad. Only these isolate a node or move the breaker.
    static bool is_backend_failure(ErrorCode error) noexcept {
        switch (error) {
            case ErrorCode::SOCKET_IO_ERROR:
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
    //
    // Both families are registered. A name that answers with an A and an AAAA record is two
    // replicas as far as this client is concerned -- the host publishes both because both are
    // reachable -- and dropping the v6 half would leave the balancer a replica it never uses
    // and the caller a name that resolves to two addresses but pays for one.
    //
    // The budget is not divided between them. The ceiling is the process-wide
    // ConnectionBudget every pool acquires against, so a dual-stack name may hold as many
    // channels as a v4-only one did; it just spends them across two nodes. Halving a per-node
    // share would leave half the ceiling unspendable the moment a name gained an address.
    //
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
        if (endpoints.empty()) {
            TINYRPC_LOG_WARN("%s resolved to no address at all", name.c_str());
            return ErrorCode::NOT_FOUND;
        }
        for (const Endpoint& endpoint : endpoints) {
            std::string node_name = name;
            if (endpoints.size() > 1) {
                node_name.append("/");
                node_name.append(endpoint.address);
            }
            const Expected<void> added =
                add_resolved_locked(std::move(node_name), endpoint, weight, zone);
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
        auto shared =
            std::make_unique<SharedChannelPool>(node->host(), node->port(), options_.pool);
        if (options_.budget != nullptr && !shared->set_budget(options_.budget)) {
            TINYRPC_LOG_WARN("node %s shared pool starts without a connection budget",
                             node->name().c_str());
        }
        pools_.push_back(NodeSlot{node, std::move(pool), std::move(shared)});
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
            iterator->shared->begin_drain();
            draining_.push_back(
                DrainingPool{node->name(), std::move(iterator->pool), std::move(iterator->shared)});
            // The node object outlives its slot: tables published before this moment still
            // point at it.
            balancer_->retire(node);
            iterator = pools_.erase(iterator);
        }
    }

    void prune_draining_locked() {
        const std::uint64_t now = now_millis();
        for (auto iterator = draining_.begin(); iterator != draining_.end();) {
            // A draining shared pool lends nothing more, so nothing else ticks for it: this is
            // where the channels whose last call just ended are let go.
            iterator->shared->sweep(now);
            if (iterator->pool->live_count() == 0 && iterator->shared->live_count() == 0) {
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

    SharedChannelPool* find_shared_pool(const BackendNode* node) const noexcept {
        const PoolTable* table = table_.load(std::memory_order_acquire);
        if (table == nullptr) {
            return nullptr;
        }
        for (const PoolSlot& slot : table->slots) {
            if (slot.node == node) {
                return slot.shared;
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
            table->slots.push_back(PoolSlot{slot.node, slot.pool.get(), slot.shared.get()});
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
    // How an attempt that failed is decided on: the policy, what a repeat is paid for with, and
    // the schedule it waits out. The hooks are the ones the retry link uses, so a facade repeat
    // and a channel repeat pace themselves the same way.
    RetryPolicy retry_;
    std::shared_ptr<RetryBudget> retry_budget_;
    RetryHooks retry_hooks_ = default_retry_hooks();
    std::atomic<std::uint64_t> attempts_{0};
    std::atomic<std::uint64_t> retry_budget_refusals_{0};
    mutable std::atomic<std::uint64_t> published_attempts_{0};
    mutable std::atomic<std::uint64_t> published_retry_budget_refusals_{0};
    // What each node's budget refusals read when they were last published. Keyed by node name,
    // because that is the label the scrape carries and the only handle a reader has on it.
    mutable std::mutex published_budget_mutex_;
    mutable std::map<std::string, std::uint64_t> published_budget_refusals_;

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
    std::shared_ptr<::tinyrpc::util::internal::MpscQueue<registry::RegistryDelta>> deltas_;
    registry::Subscription subscription_;

    std::vector<std::unique_ptr<TracePipeline>> retired_pipelines_;
    std::atomic<const TracePipeline*> pipeline_{nullptr};
    // Trace id stamped on every attempt. Unset means the facade mints one when it traces
    // and sends nothing when it does not.
    std::optional<codec::TraceId> trace_id_;
};

}  // namespace detail

TINYRPC_CORE_INLINE RpcClient::ClientStream::ClientStream(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

TINYRPC_CORE_INLINE RpcClient::ClientStream::ClientStream(ClientStream&& other) noexcept
    : impl_(std::move(other.impl_)) {}

TINYRPC_CORE_INLINE RpcClient::ClientStream& RpcClient::ClientStream::operator=(
    ClientStream&& other) noexcept {
    if (this != &other) {
        close();
        impl_ = std::move(other.impl_);
    }
    return *this;
}

TINYRPC_CORE_INLINE RpcClient::ClientStream::~ClientStream() {
    close();
}

TINYRPC_CORE_INLINE Expected<void> RpcClient::ClientStream::send(BufferView payload) {
    if (impl_ == nullptr) {
        return ErrorCode::CONNECTION_CLOSED;
    }
    return impl_->stream.send(payload);
}

TINYRPC_CORE_INLINE Expected<bool> RpcClient::ClientStream::recv(Buffer& out) {
    if (impl_ == nullptr) {
        return ErrorCode::CONNECTION_CLOSED;
    }
    return impl_->stream.recv(out);
}

TINYRPC_CORE_INLINE Expected<void> RpcClient::ClientStream::finish() {
    if (impl_ == nullptr) {
        return ErrorCode::CONNECTION_CLOSED;
    }
    return impl_->stream.finish();
}

TINYRPC_CORE_INLINE Expected<void> RpcClient::ClientStream::fail(ErrorCode error) {
    // The caller has no status channel of its own: the only way to tell the server
    // that a caller-side failure ended the conversation is to cancel it.
    (void)error;
    if (impl_ != nullptr) {
        impl_->stream.cancel();
    }
    return make_ok();
}

TINYRPC_CORE_INLINE void RpcClient::ClientStream::cancel() {
    if (impl_ != nullptr) {
        impl_->stream.cancel();
    }
}

TINYRPC_CORE_INLINE bool RpcClient::ClientStream::valid() const noexcept {
    return impl_ != nullptr && impl_->lease.valid();
}

TINYRPC_CORE_INLINE std::uint64_t RpcClient::ClientStream::request_id() const noexcept {
    return impl_ == nullptr ? 0 : impl_->stream.request_id();
}

TINYRPC_CORE_INLINE const std::string& RpcClient::ClientStream::node_name() const noexcept {
    static const std::string empty;
    return impl_ == nullptr ? empty : impl_->node_name;
}

TINYRPC_CORE_INLINE void RpcClient::ClientStream::close() {
    if (impl_ == nullptr || impl_->owner == nullptr) {
        return;
    }
    std::shared_ptr<detail::RpcClientCore> owner = std::exchange(impl_->owner, nullptr);
    const std::optional<ErrorCode> failure = impl_->stream.failure();
    const std::uint64_t now_ms = RpcClient::now_millis();
    // Three ways a stream ends and only two of them are a verdict about the node: the backend
    // failed, the conversation completed, or the caller walked away mid flight. The third is
    // settled by the guard's release below, which returns the count without touching health --
    // a caller that gave up is not evidence against a node.
    if (failure.has_value() && detail::RpcClientCore::is_backend_failure(*failure)) {
        impl_->attempt.fail(now_ms);
        owner->breaker_.on_failure(now_ms);
    } else if (!failure.has_value() && impl_->stream.input_closed()) {
        impl_->attempt.succeed();
        owner->breaker_.on_success();
    }
    const codec::RpcStatus status =
        failure.has_value() ? codec::to_rpc_status(*failure) : codec::RpcStatus::OK;
    detail::RpcClientCore::emit_span(impl_->pipeline, impl_->span, impl_->service, impl_->method,
                                     status, impl_->node);
    // The handle is spent here rather than when the caller lets it go: the lease rides in the
    // Impl, so releasing it now is what returns the channel to the pool at the moment the
    // stream is over. A caller that reports its outcome and keeps the handle -- to log the node
    // or to read it after the fact -- would otherwise hold a pooled connection, and a pool
    // waiting for it to drain would never be reclaimed.
    //
    // Destruction order inside the Impl is what makes the release safe: the stream is declared
    // before the lease, so its END is written on the connection the lease still owns.
    impl_.reset();
}

TINYRPC_CORE_INLINE RpcClient::RpcClient(Options options)
    : core_(std::make_shared<detail::RpcClientCore>(std::move(options))) {}
TINYRPC_CORE_INLINE RpcClient::~RpcClient() = default;
TINYRPC_CORE_INLINE Expected<void> RpcClient::add_node(std::string name, std::string host,
                                                       std::uint16_t port, std::uint32_t weight,
                                                       std::string zone) {
    return core_->add_node(std::move(name), std::move(host), port, weight, std::move(zone));
}
TINYRPC_CORE_INLINE Expected<void> RpcClient::set_registry(
    std::unique_ptr<registry::Registry> discovery) {
    return core_->set_registry(std::move(discovery));
}
TINYRPC_CORE_INLINE std::size_t RpcClient::apply_registry_deltas(std::size_t max_deltas) {
    return core_->apply_registry_deltas(max_deltas);
}
TINYRPC_CORE_INLINE std::size_t RpcClient::live_connection_count() const {
    return core_->live_connection_count();
}
TINYRPC_CORE_INLINE std::size_t RpcClient::draining_node_count() const {
    return core_->draining_node_count();
}
TINYRPC_CORE_INLINE std::shared_ptr<ConnectionBudget> RpcClient::connection_budget() const {
    return core_->connection_budget();
}
TINYRPC_CORE_INLINE Expected<void> RpcClient::set_balancer(std::unique_ptr<LoadBalancer> balancer) {
    return core_->set_balancer(std::move(balancer));
}
TINYRPC_CORE_INLINE Expected<Buffer> RpcClient::call(std::string_view service,
                                                     std::string_view method, BufferView request,
                                                     std::uint32_t timeout_ms,
                                                     std::string_view routing_key) {
    return core_->call(service, method, request, timeout_ms, routing_key);
}
TINYRPC_CORE_INLINE std::future<Expected<Buffer>> RpcClient::call_async(
    std::string_view service, std::string_view method, BufferView request, std::uint32_t timeout_ms,
    std::string_view routing_key) {
    return core_->call_async(service, method, request, timeout_ms, routing_key);
}
TINYRPC_CORE_INLINE Expected<Buffer> RpcClient::call(std::string_view service,
                                                     std::string_view method, BufferView request,
                                                     const CallOptions& options,
                                                     std::uint32_t timeout_ms,
                                                     std::string_view routing_key) {
    return core_->call(service, method, request, timeout_ms, routing_key, options);
}
TINYRPC_CORE_INLINE std::future<Expected<Buffer>> RpcClient::call_async(
    std::string_view service, std::string_view method, BufferView request,
    const CallOptions& options, std::uint32_t timeout_ms, std::string_view routing_key) {
    return core_->call_async(service, method, request, timeout_ms, routing_key, options);
}
TINYRPC_CORE_INLINE void RpcClient::set_trace_pipeline(std::shared_ptr<trace::Sampler> sampler,
                                                       std::shared_ptr<trace::Exporter> exporter) {
    core_->set_trace_pipeline(std::move(sampler), std::move(exporter));
}
TINYRPC_CORE_INLINE bool RpcClient::tracing() const noexcept {
    return core_->tracing();
}
TINYRPC_CORE_INLINE void RpcClient::set_trace_context(codec::TraceId trace_id) noexcept {
    core_->set_trace_context(trace_id);
}
TINYRPC_CORE_INLINE void RpcClient::set_trace_context(
    const codec::FrameMetadata& metadata) noexcept {
    core_->set_trace_context(metadata);
}
TINYRPC_CORE_INLINE void RpcClient::clear_trace_context() noexcept {
    core_->clear_trace_context();
}
TINYRPC_CORE_INLINE RpcClient::LoadBalancer& RpcClient::balancer() noexcept {
    return core_->balancer();
}
TINYRPC_CORE_INLINE const RpcClient::LoadBalancer& RpcClient::balancer() const noexcept {
    return core_->balancer();
}
TINYRPC_CORE_INLINE RpcClient::CircuitBreaker& RpcClient::breaker() noexcept {
    return core_->breaker();
}
TINYRPC_CORE_INLINE RpcClient::TokenBucketRateLimiter& RpcClient::limiter() noexcept {
    return core_->limiter();
}
TINYRPC_CORE_INLINE std::size_t RpcClient::node_count() const noexcept {
    return core_->node_count();
}
TINYRPC_CORE_INLINE void RpcClient::publish_metrics(metrics::Registry& registry) const {
    core_->publish_metrics(registry);
}
TINYRPC_CORE_INLINE Expected<RpcClient::ClientStream> RpcClient::open_stream(
    std::string_view service, std::string_view method, BufferView first, std::uint32_t timeout_ms,
    std::string_view routing_key) {
    return core_->open_stream(service, method, first, timeout_ms, routing_key);
}
TINYRPC_CORE_INLINE std::function<
    Expected<std::unique_ptr<idl::MessageStream>>(std::string_view, std::string_view, BufferView)>
RpcClient::stream_opener() {
    return core_->stream_opener();
}

TINYRPC_CORE_INLINE std::uint64_t RpcClient::now_millis() noexcept {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch())
            .count());
}

// NOLINTEND(misc-definitions-in-headers)
}  // namespace tinyrpc::rpc
