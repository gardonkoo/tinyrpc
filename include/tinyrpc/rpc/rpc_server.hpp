#ifndef TINYRPC_RPC_RPC_SERVER_HPP
#define TINYRPC_RPC_RPC_SERVER_HPP

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/concurrency/thread_pool.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/governance/edge_policy.hpp"
#include "tinyrpc/governance/identity_limiter.hpp"
#include "tinyrpc/governance/peer_limiter.hpp"
#include "tinyrpc/idl/message_stream.hpp"
#include "tinyrpc/net/connection_manager.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/rpc/identity_limit.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/rpc/peer_limit.hpp"
#include "tinyrpc/trace/exporter.hpp"
#include "tinyrpc/trace/sampler.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::codec {
class Compressor;
}

namespace tinyrpc::metrics {
class Registry;
}

namespace tinyrpc {
class Reactor;
}

namespace tinyrpc::rpc {

namespace detail {
class RpcServerCore;
}

// Unary RPC endpoint: accepts connections, decodes request frames, routes them
// to a registered service handler and writes the response frame back with the
// same request id.
//
// Two modes are supported:
//  - external reactor: the caller owns one Reactor, calls start() and then
//    runs reactor.run() on its own thread (used by the unit tests);
//  - own reactor pool: construct with a reactor count, call start() and then
//    start_background(). One listener accepts on the first reactor and hands
//    each new connection to the next reactor in round-robin order.
//
// The implementation lives behind a pimpl so the public header does not pull
// in the connection, metrics, tracing and compression internals.
class RpcServer {
public:
    using Clock = std::chrono::steady_clock;

    // Handler receives the method name and the decoded request payload and
    // returns the response payload. It runs on a reactor thread and must not
    // block for long.
    using Handler = std::function<Expected<Buffer>(std::string_view method, BufferView request)>;

    // The same job, written into a buffer the caller owns, so the reply path
    // can reuse its scratch storage across requests.
    using InPlaceHandler =
        std::function<Expected<void>(std::string_view method, BufferView request, Buffer& out)>;

    // One in-flight async request. The context owns the service and method names
    // and the request bytes, because the frame's views point into the connection's
    // read buffer and that buffer is reused as soon as the frame is consumed.
    class RequestContext {
    public:
        RequestContext(RequestContext&& other) noexcept;
        RequestContext& operator=(RequestContext&& other) noexcept;

        const std::string& service() const noexcept;

        const std::string& method() const noexcept;

        std::uint64_t request_id() const noexcept;

        // Deadline, trace id and span id the caller attached, if any.
        const codec::FrameMetadata& metadata() const noexcept;

        // Queues the response. Idempotent: the second call is dropped.
        void reply(Expected<Buffer> response) const;

        // True once the caller has cancelled this request.
        bool cancelled() const noexcept;

    private:
        friend class RpcServer;
        friend class detail::RpcServerCore;

        struct State;

        explicit RequestContext(std::shared_ptr<State> state);

        std::shared_ptr<State> state_;
    };

    // One open stream, as the handler that serves it sees it.
    class ServerStream final : public idl::MessageStream {
    public:
        // Waits for the next message. True when one arrived, false when the peer ended the
        // stream, and an error when there is nothing more to read from it.
        Expected<bool> recv(Buffer& out) override;

        // Queues one message for the peer.
        Expected<void> send(BufferView payload) override;

        // Ends the stream with OK. A stream that is already over -- the peer cancelled,
        // the connection closed, the deadline passed or the server is shutting down --
        // returns OK without writing a second END, because the first caller wins.
        Expected<void> finish() override;

        // Ends the stream with the status the error maps to, under the same first-wins
        // rule as finish(). Either call is the stream's settlement: completion hooks,
        // metrics, the audit line and a limiter slot are released here rather than when
        // the handler returns.
        Expected<void> fail(ErrorCode error) override;

        bool cancelled() const;

        const std::string& service() const noexcept;
        const std::string& method() const noexcept;
        std::uint64_t request_id() const noexcept;

    private:
        friend class RpcServer;
        friend class detail::RpcServerCore;

        struct State;

        explicit ServerStream(std::shared_ptr<State> state);

        // Sends the END frame and closes the stream. The first caller wins.
        Expected<void> end(ErrorCode error);

        std::shared_ptr<State> state_;
    };

    // Runs on a worker thread and owns the stream for the length of the call. Returning
    // without a verdict ends the stream with OK; the call itself may already have ended
    // through a cancel, a close or the deadline, in which case it settled before the
    // handler returned and the handler's later writes are refused.
    using StreamHandler = std::function<void(ServerStream stream)>;

    // Runs on a worker thread with the request bytes handed over, and answers
    // through the context.
    using AsyncHandler = std::function<void(RequestContext context, Buffer request)>;

    struct Options {
        ConnectionManager::Options connections;

        // Worker threads that run async handlers. Zero keeps every handler on
        // the reactor thread.
        std::size_t worker_count = 0;

        // Queue capacity and idle timeout of that pool.
        ThreadPool::Options workers;

        // Services that get a pool of their own, sized to the value.
        std::unordered_map<std::string, std::size_t> service_workers;

        // Where a newly accepted connection lands when the server owns several reactors.
        bool accept_weighted = false;

        // Scores every reactor on each accept, compares the score based pick with the round
        // robin one and reports the difference, while still placing by round robin. It is how
        // an operator reads whether a pool wants weighting before switching it on. Setting it
        // together with accept_weighted is allowed but redundant: weighting already decides by
        // score, and the same comparison is counted there without reading the scores twice.
        bool accept_shadow = false;

        // Span pipeline. An exporter is what switches tracing on.
        std::shared_ptr<trace::Exporter> exporter;

        // Verdict per request, taken from the trace id so every hop of one trace
        // agrees. Empty keeps everything.
        std::shared_ptr<trace::Sampler> sampler;

        // Policy links that see every routed request before it reaches a handler.
        InterceptorChain interceptors;

        // Whether the server owns the per peer shed. Off by default: the budget is a capacity
        // decision, and a library cannot know the capacity of the process embedding it. The
        // shipped numbers are three orders of magnitude below what one peer reaches when
        // nothing stands in its way -- a single loopback connection in
        // `bm_unary_echo_pipelined` moved 5.1 million calls a second on the machine
        // `bench/baseline.json` was recorded on -- so a default that sheds is a default that
        // refuses a client doing its job. Turn it on and tune `peer_limit` to the rate the
        // deployment can serve; the link is appended after the caller's own links, so an auth
        // link added first still refuses before this one spends a bucket token.
        bool use_peer_limit = false;
        governance::PeerLimitOptions peer_limit{};

        // Per identity shedding. Off by default, because it only means something once an auth
        // link resolves an identity: a call without one is charged against its peer bucket at
        // this limiter's tighter rate, so switching it on without auth is the same knob as
        // halving the peer budget under another name.
        bool use_identity_limit = false;
        governance::IdentityLimitOptions identity_limit{};

        // Per method capacity: how many calls one method may hold in flight at once, with an
        // override per method and a default for the rest. Off by default for the reason the
        // peer shed is off: the bound is a capacity decision, and a library cannot know the
        // capacity of the process embedding it. On, it is what keeps one expensive method from
        // filling the shared worker pool while every other method's callers wait.
        //
        // The quota bounds how much of the pool one method occupies; it does not reserve a
        // worker for anyone. A deployment that relies on it to guarantee headroom for a second
        // method sets its overrides so their sum stays below `worker_count`, or gives that
        // method a pool of its own through `service_workers`.
        bool use_method_quota = false;
        ConcurrencyLimitOptions method_quota{};

        // Any of the three above whose slot the caller already filled in `interceptors` is
        // refused by start(): two limiters in one chain each see half the traffic and shed at
        // twice the intended rate, which is not a configuration any deployment means.

        // The per peer share of this listener: how many sockets one aggregated peer holds, how
        // often one connection may ask, and how fast a connection that started a request has to
        // keep sending it. Null -- the default -- means the global connection cap and the
        // per connection byte budgets are the only bounds, which is what every earlier version
        // did. The same policy the HTTP accept paths take, so one deployment answers "is this
        // caller too loud" once instead of once per protocol.
        //
        // A policy is what turns "the process has a ceiling" into "one caller has a share". The
        // refusals differ from the global cap by design: a socket over the connection share is
        // closed before a transport is built for it, a request over the rate is answered with
        // OVERLOADED and the connection stays up, and a connection that falls behind its read
        // budget is closed the way an unfinished frame already is.
        std::shared_ptr<governance::EdgePolicy> edge_policy;

        // Payload compression, null when this server sends and accepts plain
        // payloads only.
        std::shared_ptr<const codec::Compressor> compressor;

        // Where the record layer comes from: the [tls] section, or plain TCP while disabled.
        // Built with `tls::make_assembly(...)`; a reload reaches the next accepted connection,
        // because every accept asks this assembly again rather than reusing a decided stream.
        tinyrpc::tls::Assembly tls{};
    };

    explicit RpcServer(Reactor& reactor,
                       ConnectionManager::Options options = ConnectionManager::Options{});

    // External reactor mode with an async handler pool.
    explicit RpcServer(Reactor& reactor, Options options);

    // One reactor thread per endpoint; a single listener dispatches accepted
    // connections round-robin across them.
    explicit RpcServer(std::size_t reactor_count,
                       ConnectionManager::Options options = ConnectionManager::Options{});

    explicit RpcServer(std::size_t reactor_count, Options options);

    ~RpcServer();

    RpcServer(const RpcServer&) = delete;
    RpcServer& operator=(const RpcServer&) = delete;

    Expected<void> register_service(std::string name, Handler handler);

    // Registers a service whose handler runs on the worker pool.
    Expected<void> register_async_service(std::string name, AsyncHandler handler);

    // Registers a service that speaks streams. Refused without workers.
    Expected<void> register_stream_service(std::string name, StreamHandler handler);

    // Registers a service whose payload the generated dispatcher encodes straight
    // into a buffer the reply path owns.
    Expected<void> register_in_place_service(std::string name, InPlaceHandler handler);

    // Registers a service that speaks both ways.
    Expected<void> register_mixed_service(std::string name, Handler handler,
                                          StreamHandler stream_handler);

    // The in-place form of register_mixed_service.
    Expected<void> register_mixed_service(std::string name, InPlaceHandler handler,
                                          StreamHandler stream_handler);

    // The service names this server answers, in registration order.
    std::vector<std::string> service_names() const;

    // Runs one unary call through the same interceptor chain and handler table
    // a native frame takes, and returns the reply payload. `headers` is the transport's own
    // header channel: the caller's headers in, the reply's headers out. A transport without
    // one passes nothing, and the call then has no headers in either direction.
    Expected<Buffer> invoke_unary(std::string_view service, std::string_view method,
                                  BufferView request, codec::FrameMetadata metadata = {},
                                  CallHeaders headers = {});

    // The same call, with the reply written into a buffer the caller keeps instead of one
    // allocated per call. A caller that answers many requests in a row hands the same buffer
    // back each time: it is cleared before the handler runs and keeps its capacity, so the
    // steady state allocates nothing. When neither the registration nor the chain can answer
    // in place -- a by-value handler, or a link that replaces the payload -- the reply is
    // produced as a value and appended, which still leaves `out` holding one capacity for the
    // whole run. Because the reply lands in the caller's buffer, it is a view of that buffer
    // and stays valid until the next call.
    Expected<void> invoke_unary_into(std::string_view service, std::string_view method,
                                     BufferView request, Buffer& out,
                                     codec::FrameMetadata metadata = {}, CallHeaders headers = {});

    // Runs one streaming call over a stream the transport provides, through the same
    // registration table, interceptor chain, completion hooks and one-settlement rule a stream
    // that arrived on this server's own connections takes. The returned verdict is admission:
    // OK means a worker now owns the stream, and anything else means the caller still owns it
    // and should end it.
    //
    // What this path deliberately has no opinion on is time. There is no request id, no
    // connection and no deadline wheel here, because the caller that owns the transport owns
    // its clock: a deadline or a cancellation arrives as a failure from that transport, not as
    // a frame this server can time out.
    Expected<void> invoke_stream(std::string_view service, std::string_view method,
                                 std::shared_ptr<idl::MessageStream> transport,
                                 codec::FrameMetadata metadata = {});

    Expected<void> start(std::string_view ip, std::uint16_t port);

    // Starts the async worker pool once the listener is up.
    Expected<void> start_workers();

    // One pool per isolated service.
    Expected<void> validate_service_workers() const;

    Expected<void> start_service_pools();

    // The pool that runs a service's handlers.
    ThreadPool* workers_for(std::string_view service) const;

    // Spawns one thread per owned reactor.
    void start_background();

    // Closes the listeners and the reactors.
    void stop();

    // Stops accepting new work, waits up to `grace` for in-flight requests,
    // then closes the reactor pool. Idempotent.
    void shutdown(std::chrono::milliseconds grace);

    bool draining() const noexcept;

    std::uint32_t inflight_requests() const noexcept;

    std::uint16_t port() const noexcept;

    std::size_t service_count() const noexcept;

    std::size_t reactor_count() const noexcept;

    std::uint64_t request_count() const noexcept;

    std::uint64_t failure_count() const noexcept;

    // Optional Prometheus counters. Passing nullptr detaches the registry.
    void set_metrics(metrics::Registry* registry) noexcept;

    // Where the line written when a stream ends goes.
    void set_stream_audit_sink(audit::Sink sink);

    // Publishes gauges that are cheap to read at scrape time.
    void publish_metrics(metrics::Registry& registry) const;

    // The buckets the standard options installed, null when the matching switch is off or the
    // caller owns the slot. Exposed so a config binder can be handed the live object: the
    // limiters below are shared with the chain, so a setter called from another thread takes
    // effect on the next call without re-registering anything.
    std::shared_ptr<governance::PeerRateLimiter> peer_limiter() const noexcept;

    std::shared_ptr<governance::IdentityRateLimiter> identity_limiter() const noexcept;

    std::shared_ptr<ConcurrencyLimiter> method_quota_limiter() const noexcept;

    // Per pool gauges and shed counts.
    void publish_pool_metrics(metrics::Registry& registry) const;

    // Only meaningful in the external reactor mode; the first endpoint manager.
    ConnectionManager* connections() noexcept;

    // Per endpoint accepted connections.
    std::uint64_t accepted_count(std::size_t index) const noexcept;

    std::uint64_t accepted_count() const noexcept;

    // Accepted connections where the score based placement was known, and how many of those
    // landed on (or would have landed on) a different reactor than round robin picked. Both
    // stay zero unless accept_weighted or accept_shadow is set, so a default server pays
    // neither the score reads nor the counters.
    std::uint64_t accept_comparisons() const noexcept;

    std::uint64_t accept_divergences() const noexcept;

private:
    // Shared, not unique: work a handler still owes after stop() reaches the core
    // through a weak reference, and has to find either a live core or nothing at all.
    std::shared_ptr<detail::RpcServerCore> core_;
};

}  // namespace tinyrpc::rpc

#if defined(TINYRPC_HEADER_ONLY)
#include "tinyrpc/detail/rpc_server_impl.hpp"
#endif

#endif  // TINYRPC_RPC_RPC_SERVER_HPP