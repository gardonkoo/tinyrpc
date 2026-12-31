#ifndef TINYRPC_RPC_RPC_CLIENT_HPP
#define TINYRPC_RPC_RPC_CLIENT_HPP

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/governance/circuit_breaker.hpp"
#include "tinyrpc/governance/load_balancer.hpp"
#include "tinyrpc/governance/rate_limiter.hpp"
#include "tinyrpc/idl/message_stream.hpp"
#include "tinyrpc/rpc/connection_pool.hpp"
#include "tinyrpc/rpc/retry.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::metrics {
class Registry;
}

namespace tinyrpc::registry {
class Registry;
}

namespace tinyrpc::trace {
class Exporter;
class Sampler;
}  // namespace tinyrpc::trace

namespace tinyrpc::rpc {

namespace detail {
class RpcClientCore;
}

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

// What a call declares about itself, beyond its bytes. Both fields are about a repeat: the
// facade will not repeat a call that did not say one of them, because half of a unary failure is
// indistinguishable from "the peer ran it and the answer was lost".
struct CallOptions {
    // Exactly `codec::RPC_METADATA_IDEMPOTENCY_KEY_SIZE` bytes, or the call is refused before it
    // spends a bucket token: a truncated key dedups two different calls together. The key reaches
    // the server, where `make_idempotency_interceptor` replays the first answer for a repeat
    // instead of running the handler a second time.
    std::optional<std::string> idempotency_key;
    // The call carries no side effect a repeat could duplicate, so it may be repeated even after
    // its frame reached the peer.
    bool repeatable = false;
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
    // Whether this client joins the process wide ceiling by default. On, because the point
    // of the ceiling is that clients built by different parts of a process cannot together
    // exhaust the descriptor budget, which only holds if they are on unless asked otherwise.
    // Set false to run with no ceiling beyond the per node cap; an explicit `budget` always
    // wins over this flag.
    bool use_shared_budget = true;
    // How the facade repeats an attempt that may be repeated. `max_attempts` counts the first
    // attempt, so 1 turns repetition off; the default tries three times, because repeating is
    // what turns a node that went away between two calls into a call that answered.
    RetryPolicy retry{};
    // What a repeat is paid for with. Null leaves the policy as the only bound, which is what a
    // single client wants; a budget shared by every facet in a process is what keeps them from
    // amplifying the same wobble together.
    std::shared_ptr<RetryBudget> retry_budget;
};

// Client side facade that composes the governance components the framework
// already ships into one call path:
//
//   rate limiter -> load balancer -> per node channel pool -> circuit breaker
//                 -> RpcChannel::call -> report success/failure
//
// The implementation lives behind a pimpl so the public header does not pull
// in the resolver, registry, MPSC queue and tracing span internals.
class RpcClient {
public:
    using Clock = std::chrono::steady_clock;
    using BackendNode = governance::BackendNode;
    using CircuitBreaker = governance::CircuitBreaker;
    using LoadBalancer = governance::LoadBalancer;
    using Options = RpcClientOptions;
    using TokenBucketRateLimiter = governance::TokenBucketRateLimiter;

    explicit RpcClient(Options options = Options{});

    RpcClient(const RpcClient&) = delete;
    RpcClient& operator=(const RpcClient&) = delete;

    ~RpcClient();

    // Registers a backend and creates its channel pool. The name is for logging and for
    // matching registry deltas; host may be a name or a literal, and a name that resolves
    // to several addresses becomes one node per address. That is the first of the two
    // places allowed to resolve, the other being a registry delta -- both run on a
    // caller's thread, never on a reactor.
    Expected<void> add_node(std::string name, std::string host, std::uint16_t port,
                            std::uint32_t weight = 1, std::string zone = {});

    // Attaches a registry and takes its first snapshot. Effective before the first call:
    // the designed use is a client that learns its backends from discovery, not one that
    // mixes a hand written table with a subscribed one.
    Expected<void> set_registry(std::unique_ptr<registry::Registry> discovery);

    // Applies up to `max_deltas` queued changes on this thread and returns how many it
    // took. Bounded because each one may resolve a name, and a burst should be spread
    // over several calls rather than stall one.
    std::size_t apply_registry_deltas(std::size_t max_deltas = REGISTRY_MAX_DELTAS_PER_APPLY);

    // Channels still held by a call, across every node this facade knows. A draining node
    // reaches zero once the calls that were already on it have finished, and that is the
    // moment its pool may be destroyed.
    std::size_t live_connection_count() const;

    std::size_t draining_node_count() const;

    // The ceiling this client's pools charge against: the shared process budget unless the
    // options named one or turned sharing off, in which case this is null and only the per
    // node cap applies. Exposed so an operator can read how much of the process budget this
    // client is holding without reaching into the pools.
    std::shared_ptr<ConnectionBudget> connection_budget() const;

    // Replaces the built-in strategy. Only valid before the first add_node(),
    // because the balancer owns the node objects the pool table points at.
    Expected<void> set_balancer(std::unique_ptr<LoadBalancer> balancer);

    // The same call, declaring what a repeat of it would mean. Without either field the call is
    // still repeated when it provably never left this process -- a dial or a negotiation that
    // failed -- and never after its bytes were written.
    Expected<Buffer> call(std::string_view service, std::string_view method, BufferView request,
                          const CallOptions& options, std::uint32_t timeout_ms = 0,
                          std::string_view routing_key = {});

    // The async twin of the overload above.
    std::future<Expected<Buffer>> call_async(std::string_view service, std::string_view method,
                                             BufferView request, const CallOptions& options,
                                             std::uint32_t timeout_ms = 0,
                                             std::string_view routing_key = {});

    // Issues one unary call through the whole governance chain, as one traced attempt.
    // The optional routing key is what a consistent-hash balancer places a call by: two
    // calls carrying the same key reach the same node while the pool keeps its shape, and
    // the strategies that do not place by key ignore it. A retry of one call passes the same
    // key, or the retry would land on a node the first attempt never touched.
    Expected<Buffer> call(std::string_view service, std::string_view method, BufferView request,
                          std::uint32_t timeout_ms = 0, std::string_view routing_key = {});

    // The same attempt, split where the frame reaches the wire: the bucket, the choice of node,
    // the connection, the breaker and the ids all run before this returns, the answer and its
    // verdict are collected later by whoever waits on the future.
    //
    // Unary calls share their connections, so what bounds concurrency is
    // CLIENT_MAX_INFLIGHT_PER_CONNECTION per connection rather than the connection count, and a
    // connection that fails takes the calls riding it with it.
    //
    // The facade must outlive the future: the verdict it records for the balancer and the
    // breaker is applied when the caller collects.
    std::future<Expected<Buffer>> call_async(std::string_view service, std::string_view method,
                                             BufferView request, std::uint32_t timeout_ms = 0,
                                             std::string_view routing_key = {});

    // Span pipeline of this facade. The exporter is the switch, the same way it is on
    // a channel: with none set no span is produced, no id is minted and the wire
    // carries only the context the caller set.
    void set_trace_pipeline(std::shared_ptr<trace::Sampler> sampler,
                            std::shared_ptr<trace::Exporter> exporter);

    bool tracing() const noexcept;

    // Trace this facade stamps its attempts with. Zero means none: an untraced facade
    // leaves the wire as it was. Only the trace id is taken from the context, because
    // the span id belongs to the attempt -- setting one here would make a retry
    // indistinguishable from the call it retried. Like the channel's context, this is a
    // plain member, so set it before issuing calls rather than while other threads are
    // inside call().
    void set_trace_context(codec::TraceId trace_id) noexcept;

    // Adopts the trace of the request being served, so a handler that fans out on
    // behalf of its caller keeps the trace whole while still opening its own span.
    void set_trace_context(const codec::FrameMetadata& metadata) noexcept;

    void clear_trace_context() noexcept;

    LoadBalancer& balancer() noexcept;

    const LoadBalancer& balancer() const noexcept;

    CircuitBreaker& breaker() noexcept;

    TokenBucketRateLimiter& limiter() noexcept;

    std::size_t node_count() const noexcept;

    // Publishes what this facade's retry path did, as deltas for a scrape: attempts
    // started -- the first try included, so a caller that knows its own request count
    // reads the repeat rate off it -- and repeats a drained retry budget refused. The
    // counters live on the facade, and the registry takes the difference since the last
    // scrape, so a registry passed in twice a minute sees only what is new.
    void publish_metrics(metrics::Registry& registry) const;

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
    class ClientStream final : public idl::MessageStream {
    public:
        ClientStream(ClientStream&& other) noexcept;

        ClientStream& operator=(ClientStream&& other) noexcept;

        ClientStream(const ClientStream&) = delete;
        ClientStream& operator=(const ClientStream&) = delete;

        ~ClientStream() override;

        Expected<void> send(BufferView payload) override;

        Expected<bool> recv(Buffer& out) override;

        Expected<void> finish() override;

        Expected<void> fail(ErrorCode error) override;

        void cancel();

        bool valid() const noexcept;

        std::uint64_t request_id() const noexcept;

        // Node the stream was opened on, empty when nothing was dialled.
        const std::string& node_name() const noexcept;

        // Reports the outcome once, gives the connection back to its pool and leaves the handle
        // spent: valid() turns false and send()/recv()/finish() answer CONNECTION_CLOSED from
        // then on. Idempotent, and called by the destructor, so a caller that lets the handle go
        // without finishing it still tells the governance layer and the trace what happened.
        void close();

    private:
        friend class RpcClient;
        friend class detail::RpcClientCore;

        struct Impl;

        explicit ClientStream(std::unique_ptr<Impl> impl);

        std::unique_ptr<Impl> impl_;
    };

    // Opens one stream through the same chain as a unary call: bucket, balancer, pool,
    // breaker, then the channel. The difference is what comes back -- the lease stays with
    // the handle -- and when the outcome is reported: on close, because that is when the
    // stream is over.
    Expected<ClientStream> open_stream(std::string_view service, std::string_view method,
                                       BufferView first = BufferView{},
                                       std::uint32_t timeout_ms = 0,
                                       std::string_view routing_key = {});

    // The opener a generated client stub wants: same chain, wrapped in the callback shape
    // idlc emits, so a generated client never has to know RpcClient exists.
    std::function<Expected<std::unique_ptr<idl::MessageStream>>(std::string_view, std::string_view,
                                                                BufferView)>
    stream_opener();

    static std::uint64_t now_millis() noexcept;

private:
    // Shared rather than owned outright, because two things outlive the call that made them: a
    // stream handle, whose lease and attempt guard live in the core, and the collector behind an
    // async call, which may be read long after this object is gone. Both hold a reference, so the
    // core -- and with it the breaker, the balancer and the pools -- stays alive until the last
    // of them is done. The core does not point back here, so this is not a cycle.
    std::shared_ptr<detail::RpcClientCore> core_;
};

}  // namespace tinyrpc::rpc

#if defined(TINYRPC_HEADER_ONLY)
#include "tinyrpc/detail/rpc_client_impl.hpp"
#endif

#endif  // TINYRPC_RPC_RPC_CLIENT_HPP