// Implementation of RpcChannel and its stream handle.
//
// The public header declares the surface and owns a pointer to RpcChannelCore;
// the socket, pending-call and trace machinery lives here, compiled once by
// src/rpc/rpc_channel.cpp for the archive build and inlined in header-only mode.
//
// Since #195 the channel has no blocking path left: the loop and the connection on it are the
// same two objects the HTTP clients drive (net/internal/client_endpoint.hpp), the frame of a call
// leaves through that loop, and the caller's own thread only builds the frame, registers its slot
// and waits for the answer to land in it. Nothing here resolves a name, dials, shakes a handshake
// or waits for writability on the caller.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/compress/internal/estimator.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/detail/core_inline.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/internal/client_connection.hpp"
#include "tinyrpc/net/internal/client_endpoint.hpp"
#include "tinyrpc/net/io_status.hpp"
#include "tinyrpc/net/resolver.hpp"
#include "tinyrpc/net/tls/resolve.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/trace/context.hpp"
#include "tinyrpc/trace/exporter.hpp"
#include "tinyrpc/trace/sampler.hpp"
#include "tinyrpc/trace/span.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

// The body is compiled once by the archive unit and inlined in header-only mode;
// the macro is what makes the same text legal in both modes.
// NOLINTBEGIN(misc-definitions-in-headers)
namespace tinyrpc::rpc {

struct RpcChannel::Stream::State {
    std::mutex mutex;
    std::deque<Buffer> incoming;
    // Credit based window, agreed when the stream opened. A peer that never
    // advertised the feature is not flow controlled: it reads what it asked for
    // and the server's queue stays the only bound, which is what it can honour.
    bool flow_controlled = false;
    // Bytes this side may still send without hearing from the server. The value
    // being the whole window means nothing is in flight, which is when a message
    // larger than the window is allowed through.
    std::size_t credit_out = RPC_STREAM_WINDOW_BYTES;
    // Bytes read and not yet credited back to the server.
    std::size_t consumed_in = 0;
    // send() calls that had to wait for credit, summed into one metric.
    std::size_t stalls = 0;
    // Why the stream stopped being readable, empty while it is healthy. The peer's
    // END status lands here too, so a failed stream and a failed call answer alike.
    std::optional<ErrorCode> failure;
    // The peer sent END: no more messages, but sending is still allowed.
    bool input_closed = false;
    // This side sent END, so send() has nothing more to carry.
    bool output_closed = false;
    std::uint64_t request_id = 0;
    Clock::time_point deadline;
};

namespace detail {

// Shared and weak-referenceable: an asynchronous call's future outlives the channel
// object it was issued on, and both ends of that wait -- the collector and the abandon
// path -- have to know whether this state still exists rather than assume it.
//
// It is also the owner of its own endpoint: the endpoint calls back into these four methods for
// the connection it drives, which is why the owner half is inherited privately -- no caller of
// the channel ever sees that seam. What the channel adds on top of the endpoint is the slot table
// and the protocol stage above the stream: an endpoint says when bytes are up, and everything
// about request ids, versions and answers stays here.
class RpcChannelCore : public std::enable_shared_from_this<RpcChannelCore>,
                       private ::tinyrpc::net::internal::EndpointOwner {
public:
    using Clock = RpcChannel::Clock;
    using Stream = RpcChannel::Stream;
    friend class RpcChannel::Stream;

    explicit RpcChannelCore(std::string host, std::uint16_t port,
                            std::uint32_t timeout_ms = CLIENT_DEFAULT_REQUEST_TIMEOUT_MS)
        : host_(std::move(host)), port_(port), timeout_ms_(timeout_ms) {}

    RpcChannelCore(const RpcChannelCore&) = delete;
    RpcChannelCore& operator=(const RpcChannelCore&) = delete;

    ~RpcChannelCore() override {
        // A future still out there finds nothing to upgrade rather than a flag beside a
        // pointer that may already be freed: the state is shared, and both the collector
        // and the abandon path upgrade a weak reference to it.
        close();
        // Last: the endpoint destroys the driver its connection was built on inside the loop's
        // own thread, and joins it, which is why it outlives every use above.
        if (endpoint_ != nullptr) {
            endpoint_live_.store(nullptr, std::memory_order_release);
            endpoint_.reset();
        }
    }

    Expected<Buffer> call(std::string_view service, std::string_view method, BufferView request,
                          std::uint32_t timeout_ms = 0, const codec::FrameMetadata& carry = {},
                          AttemptReport* report = nullptr) {
        if (service.empty() || method.empty()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        // The ids this call travels under: the caller's context when it set one,
        // fresh ones otherwise. Minting on the client is what lets a deployment trace
        // outbound calls without touching every call site, and the server span lands
        // under the same trace without the caller naming it. Without an exporter the
        // ids stay zero, so an untraced channel puts nothing new on the wire.
        const codec::TraceId trace_id = call_trace_id();
        const std::uint64_t span_id = call_span_id();
        const trace::Span span = begin_span(trace_id, span_id);

        Expected<Buffer> result =
            call_once(service, method, request, timeout_ms, trace_id, span_id, carry, report);
        export_span(span, service, method, result);
        return result;
    }

    // Span pipeline of this channel. The exporter is the switch, the same way it is
    // on the server: with none set a call produces no span, mints no ids and sends
    // only the context the caller set.
    //
    // Exports run on the calling thread, not on a reactor, so a sink here may block
    // without stalling anyone else — the opposite of what a server exporter may do.
    void set_trace_pipeline(std::shared_ptr<trace::Sampler> sampler,
                            std::shared_ptr<trace::Exporter> exporter) noexcept {
        sampler_ = std::move(sampler);
        exporter_ = std::move(exporter);
    }

    bool tracing() const noexcept { return exporter_ != nullptr; }

    // Tears the connection down. Safe to call from any thread, and from any of the paths
    // below: the descriptor belongs to the loop now, so the teardown is what is handed there
    // rather than a lock taken here. A caller that already is the loop runs it inline, so a
    // failure discovered mid-callback can close without waiting for itself.
    //
    // Like every close in this tree it is not a retirement: a call made afterwards dials
    // again, which is what makes a retry a retry.
    void close() noexcept {
        ready_.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> guard(state_mutex_);
            negotiated_version_.reset();
            // The features were negotiated with the connection that is going away.
            peer_features_ = 0;
        }
        // Everyone still waiting is waiting on a connection that no longer exists, so they
        // are failed here rather than each discovering it at its own deadline.
        fail_all(ErrorCode::CONNECTION_CLOSED);
        // Read through the flag rather than the owning pointer: a first call on another thread
        // may be building the endpoint right now, and the flag is what that path publishes.
        ::tinyrpc::net::internal::ClientEndpoint* endpoint =
            endpoint_live_.load(std::memory_order_acquire);
        if (endpoint == nullptr) {
            return;
        }
        // The endpoint's close is the blocking twin: it hands the release to the loop and returns
        // once the connection is given back, so the frame staging this channel keeps is cleared
        // before close() answers rather than racing the next caller that posts into it.
        endpoint->close();
    }

    // Trace context this connection sends for a call that names none of its own. The ids
    // travel in the metadata block rather than in the payload, so a server can log a
    // request without the service schema knowing about them. A peer that only speaks
    // version 1 never sees them, and the call still succeeds.
    //
    // This is the right shape for a channel one caller owns. A channel shared by several
    // calls in flight must not be told anything per call -- the member would be the last
    // caller's ids stamped on the next request -- so a caller that shares carries its own
    // through the request instead, which is what `take_carried` merges.
    void set_trace_context(codec::TraceId trace_id, std::uint64_t span_id) noexcept {
        trace_id_ = trace_id;
        span_id_ = span_id;
    }

    void clear_trace_context() noexcept {
        trace_id_.reset();
        span_id_.reset();
    }

    // Adopts the trace context of the request being served, which is what makes
    // one trace span several hops: a handler that calls out passes
    // `codec::child_metadata(context.metadata(), new_span_id)` here, so the
    // downstream call carries the same trace id under a new span. Metadata with no
    // trace id clears the context instead of inventing one.
    void set_trace_context(const codec::FrameMetadata& metadata) noexcept {
        trace_id_ = metadata.trace_id;
        span_id_ = metadata.span_id;
    }

    // Installs the byte stream a call crosses.
    //
    // With no factory the channel writes to the socket itself, which is the plain TCP case
    // and stays the default. With one, the freshly connected descriptor is handed to
    // whatever the factory builds — `tls::make_transport_factory` is the intended argument
    // — and every read and write below goes through it. The seam is deliberately a
    // Transport factory rather than a TLS context: this header still knows nothing about
    // certificates, providers or a record layer, and the client side of TLS is wired in the
    // same shape as the server side.
    //
    // Install it before the first call. Changing it drops the current connection, because
    // the stream it was carrying no longer matches the configuration.
    void set_transport_factory(std::function<std::unique_ptr<Transport>(FdGuard)> factory) {
        {
            std::lock_guard<std::mutex> guard(setup_mutex_);
            if (transport_factory_ != nullptr || tls_.enabled()) {
                close();
            }
            transport_factory_ = std::move(factory);
            custom_layer_ =
                transport_factory_ != nullptr
                    ? tinyrpc::tls::Custom::from_factory(
                          std::make_shared<const tinyrpc::tls::Factory>(transport_factory_))
                    : tinyrpc::tls::Custom{};
        }
    }

    // Installs the assembly this channel dials with. Takes effect on the next connection.
    void set_tls(tinyrpc::tls::Assembly assembly) {
        std::lock_guard<std::mutex> guard(setup_mutex_);
        if (tls_.enabled() || transport_factory_ != nullptr) {
            close();
        }
        tls_ = std::move(assembly);
    }

    bool connected() const noexcept { return ready_.load(std::memory_order_acquire); }

    // Whether the peer is gone. The loop reads every socket it drives, so the peer's end is
    // noticed when it happens rather than when the next write finds out -- which is what this
    // used to answer by peeking the descriptor itself. A channel that never dialled answers
    // false, and a channel that is still connected answers false until the loop sees the end.
    bool peer_closed() noexcept { return wire_down_.load(std::memory_order_acquire); }

    // Calls this channel is waiting on. Read by the pool that shares the connection, to
    // decide between lending this one again and opening another.
    std::size_t inflight_count() const {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        return pending_.size();
    }

    // Version agreed on the current connection; empty before the first
    // successful negotiation and after close().
    std::optional<std::uint16_t> negotiated_version() const noexcept {
        std::lock_guard<std::mutex> guard(state_mutex_);
        return negotiated_version_;
    }

    const std::string& host() const noexcept { return host_; }

    std::uint16_t port() const noexcept { return port_; }

    // Links that see every call before its frame is written: attaching a credential,
    // stamping an idempotency key, counting attempts. Installed before the first call in
    // practice; a channel that is already in use picks the next chain up on its next
    // call, which is what makes a credential refresh visible without reconnecting.
    void set_interceptors(InterceptorChain chain) {
        auto next = std::make_shared<const InterceptorChain>(std::move(chain));
        std::lock_guard<std::mutex> lock(interceptors_mutex_);
        interceptors_ = std::move(next);
    }

    // The identity the chain resolved, or an empty string when there is no chain or the
    // call did not present one. Kept for a caller that wants to log what it proved.
    std::shared_ptr<const InterceptorChain> interceptors() const {
        std::lock_guard<std::mutex> lock(interceptors_mutex_);
        return interceptors_;
    }

    // Payload compression for this channel. With none installed the channel offers and
    // accepts nothing, which is the wire shape every earlier build has; with one
    // installed its feature bit joins the PING, and payloads of at least
    // RPC_COMPRESSION_MIN_PAYLOAD_SIZE travel compressed once the server answers with the
    // same bit. Install before the first call: the bit is part of the negotiation that
    // opens the connection.
    void set_compressor(std::shared_ptr<const codec::Compressor> compressor) noexcept {
        compressor_ = std::move(compressor);
    }

    bool compression_active() const noexcept { return compression_agreed(); }

    // Opens a stream. `first`, when it carries bytes, rides along with the START frame so a
    // caller that opens with a request needs one round trip instead of two. `timeout_ms` of
    // zero means the channel's default, and it bounds the whole stream: the server arms its
    // own timer from the same value, so both sides give up at the same moment.
    Expected<Stream> open_stream(std::string_view service, std::string_view method,
                                 BufferView first = BufferView{}, std::uint32_t timeout_ms = 0) {
        const std::uint32_t budget = timeout_ms == 0 ? timeout_ms_ : timeout_ms;
        const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(budget);
        // The one thing a stream needs before it opens is the negotiated feature bits, because
        // they decide whether it is flow controlled. It is the only caller that waits for the
        // connection: a unary call hands its frame over and lets its own deadline bound that.
        const Expected<void> ready = await_ready(deadline);
        if (!ready) {
            return ready.error();
        }

        auto state = std::make_shared<Stream::State>();
        state->deadline = deadline;
        state->flow_controlled = (peer_features() & RPC_FEATURE_STREAM_WINDOW) != 0U;
        codec::FrameHeader header;
        header.type = codec::MessageType::STREAM_START;
        const codec::FrameMetadata metadata = call_metadata(budget, codec::TraceId{}, 0);
        Buffer encoded;
        {
            std::lock_guard<std::mutex> send(send_mutex_);
            if (stream_count() >= RPC_STREAM_MAX_PER_CONNECTION) {
                return ErrorCode::OVERLOADED;
            }
            const std::uint64_t request_id = mint_request_id();
            header.request_id = request_id;
            const Expected<void> framed = codec::encode_frame(header, metadata, BufferView(service),
                                                              BufferView(method), first, encoded);
            if (!framed) {
                return framed.error();
            }
            state->request_id = request_id;
            {
                std::lock_guard<std::mutex> lock(pending_mutex_);
                streams_.emplace(request_id, state);
            }
            const Expected<void> posted = post_frame(std::move(encoded));
            if (!posted) {
                // Nothing was handed over, so the table entry would be a stream nobody drives.
                forget_stream(request_id);
                return posted.error();
            }
        }
        return Stream(this, std::move(state));
    }

    // Issues a unary call and returns as soon as its bytes are on the wire. The interceptor
    // chain runs for admission only, on the same terms the server uses for a handler that
    // answers later: links decide now, may refuse, and whatever hook they registered runs
    // once when the call ends.
    std::future<Expected<Buffer>> call_async(std::string_view service, std::string_view method,
                                             BufferView request, std::uint32_t timeout_ms,
                                             const codec::FrameMetadata& carry = {},
                                             AttemptReport* report = nullptr) {
        if (service.empty() || method.empty()) {
            return ready_future(ErrorCode::INVALID_ARGUMENT);
        }
        const std::uint32_t budget = timeout_ms == 0 ? timeout_ms_ : timeout_ms;
        const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(budget);
        codec::FrameMetadata metadata = call_metadata(budget, call_trace_id(), call_span_id());
        take_carried(metadata, carry);

        // Admission only, on a copy of the metadata: the links see the request, the frame
        // they leave behind is what gets written, and the completion hooks travel on to the
        // slot instead of running here.
        codec::FrameMetadata chain_metadata = metadata;
        CallContext context(service, method, chain_metadata, request);
        const std::shared_ptr<const InterceptorChain> chain = interceptors();
        std::vector<CompletionHook> hooks;
        if (chain != nullptr && !chain->empty()) {
            const Expected<Buffer> admitted =
                chain->invoke_deferred(context, []() -> Expected<Buffer> { return Buffer{}; });
            hooks = context.take_completion_hooks();
            if (!admitted) {
                run_completion_hooks(std::move(hooks), admitted);
                return ready_future(admitted.error());
            }
        }

        // No connection check in front of the frame: the frame is handed to the loop, which
        // dials if nothing is up yet and holds the frame until the handshake finished. A dial
        // that fails therefore fails this call's slot instead of being waited out here, which is
        // what makes this method return without a socket in hand.

        // Kept aside because submit moves the originals into the slot: a submit that refuses
        // the call before publishing that slot leaves the hooks with nowhere to run, and a
        // link that took a resource on admission still has to give it back.
        std::vector<CompletionHook> unhooked = hooks;
        Expected<Submitted> submitted = submit_multiplexed(service, method, request, chain_metadata,
                                                           deadline, std::move(hooks), report);
        if (!submitted) {
            run_completion_hooks(std::move(unhooked), Expected<Buffer>(submitted.error()));
            return ready_future(submitted.error());
        }
        const std::uint64_t request_id = submitted->request_id;
        std::shared_ptr<Pending> slot = std::move(submitted->slot);
        auto lifetime = std::make_shared<AsyncLifetime>();
        lifetime->core = weak_from_this();
        lifetime->slot = slot;
        lifetime->request_id = request_id;
        // Deferred, not a thread of its own: the wait happens inside whichever thread
        // collects the future, and the answer is already on its way from the loop's thread, so
        // there is nothing for a collector to drive. No pool, no detach, no thread to join --
        // the same reason the synchronous path has none.
        //
        // Weakly, so this future never keeps a connection alive for a caller nobody is waiting
        // for: a channel that dies before its answer is collected fails the call, on the terms
        // its teardown already applied to the slot.
        return std::async(
            std::launch::deferred, [weak = weak_from_this(), request_id, slot, lifetime, report]() {
                const std::shared_ptr<RpcChannelCore> core = weak.lock();
                if (core == nullptr) {
                    lifetime->settled.store(true, std::memory_order_release);
                    return finish_orphaned(slot);
                }
                Expected<Buffer> outcome = core->await_result(Submitted{request_id, slot});
                core->settle_report(slot, report);
                lifetime->settled.store(true, std::memory_order_release);
                return outcome;
            });
    }

private:
    codec::TraceId call_trace_id() const {
        if (trace_id_.has_value()) {
            return *trace_id_;
        }
        // The call this thread is inside decides the trace, so a hop that continues one
        // started elsewhere does not start a second trace beside it. An id set on the
        // channel wins over it: a caller that named one has said what it wants.
        if (const trace::TraceParent* parent = trace::current_parent(); parent != nullptr) {
            return parent->trace_id;
        }
        return tracing() ? trace::new_trace_id() : codec::TraceId{};
    }

    std::uint64_t call_span_id() const {
        if (span_id_.has_value()) {
            return *span_id_;
        }
        return tracing() ? trace::new_span_id() : 0;
    }

    // One call, with the ids it travels under decided by the caller. Kept apart from
    // call() so the span has exactly one place to start and one place to end, instead
    // of an export on every early return.
    Expected<Buffer> call_once(std::string_view service, std::string_view method,
                               BufferView request, std::uint32_t timeout_ms,
                               const codec::TraceId& trace_id, std::uint64_t span_id,
                               const codec::FrameMetadata& carry, AttemptReport* report) {
        const std::uint32_t budget = timeout_ms == 0 ? timeout_ms_ : timeout_ms;
        const auto deadline = Clock::now() + std::chrono::milliseconds(budget);

        // Several calls share the connection: each registers its request id, writes its
        // frame and waits for its own slot, so the peer answers in whatever order it
        // finishes and a slow call does not hold a fast one back. Nothing about that is
        // version dependent -- the tree speaks one protocol version and has no serial
        // mode to fall back to -- so what bounds a caller is
        // CLIENT_MAX_INFLIGHT_PER_CONNECTION, not a negotiation result.
        //
        // The metadata block is built before the chain rather than inside the transport,
        // so a link can add a tag to it; the block is what a token or a dedup key
        // travels in, and the transport only sizes and frames it.
        codec::FrameMetadata metadata = call_metadata(budget, trace_id, span_id);
        take_carried(metadata, carry);
        const std::shared_ptr<const InterceptorChain> chain = interceptors();
        // Connecting inside the transmit rather than in front of the chain is what makes a
        // retry a retry. Everything that ends an attempt -- a peer hanging up, a read error, a
        // deadline -- also closes the connection, so the repeat has to be able to dial again;
        // above the chain, the second attempt would write into the socket the first one just
        // dropped and come back with a local error the retry policy would not even repeat.
        // The connection is not brought up here: the frame is handed to the loop, which dials,
        // negotiates and then writes it. Delaying the dial until the frame exists is also what
        // makes a retry a retry -- everything that ends an attempt ends the connection with it,
        // so the repeat submits again and reaches the loop's next dial instead of writing into
        // a socket the previous attempt dropped.
        const auto transmit = [&](const codec::FrameMetadata& framed) -> Expected<Buffer> {
            return call_multiplexed(service, method, request, framed, deadline, report);
        };
        if (chain == nullptr || chain->empty()) {
            return transmit(metadata);
        }
        CallContext context(service, method, metadata, request);
        return chain->invoke(context,
                             [&transmit, &context]() { return transmit(context.metadata); });
    }

    // One call the connection is waiting on. The answer is copied in under the slot's
    // own mutex, so a waiter that wakes up already owns its bytes and never looks at
    // the receive buffer the reader is filling.
    struct Pending {
        std::mutex mutex;
        bool done = false;
        std::optional<ErrorCode> error;
        codec::RpcStatus status = codec::RpcStatus::OK;
        // The wait the server asked for before another attempt, in milliseconds; zero when the
        // answer carried no opinion, which is every answer but a capacity refusal.
        std::uint32_t server_hint_ms = 0;
        // Whether the loop managed to hand this call's whole frame to the connection. Written on
        // the loop, read when the attempt ends; atomic because the attempt can end before the
        // loop got to it (a call that gave up while its frame was still staged).
        std::atomic<bool> frame_written{false};
        Buffer payload;
        Clock::time_point deadline;
        // Completion hooks an asynchronous call's admission links left behind. They run
        // exactly once, at whichever point ends the call: the waiter that takes the answer,
        // or the abandon that gives up on it. A synchronous call leaves this empty, which is
        // why nothing about its path changes.
        std::vector<CompletionHook> hooks;
    };

    // Owns the "nobody is waiting for this any more" side of an asynchronous call. A future
    // that is destroyed without being collected destroys the lambda that carries this, and
    // that is the moment the id has to leave the table -- waiting for a peer to answer a call
    // whose result has nowhere to go would hold an in-flight slot until the connection died.
    //
    // The channel is reached by upgrading a weak reference, not by testing a flag beside a
    // raw pointer: a flag that reads true says the object existed when it was read, not that
    // it still does, and the call that follows the test is what would reach into it. When
    // the upgrade fails there is no table left to take the call out of, so what remains is
    // the slot this call owns and the hooks an admission link put in it; the shared slot is
    // what lets the hooks run without a channel to run them through.
    struct AsyncLifetime {
        std::weak_ptr<RpcChannelCore> core;
        std::shared_ptr<Pending> slot;
        std::uint64_t request_id = 0;
        std::atomic<bool> settled{false};

        ~AsyncLifetime() {
            if (settled.load(std::memory_order_acquire)) {
                return;
            }
            const std::shared_ptr<RpcChannelCore> core_state = core.lock();
            if (core_state != nullptr) {
                core_state->settle_abandoned(request_id);
                return;
            }
            (void)finish_orphaned(slot);
        }
    };

    // A call whose bytes are already on the socket and whose id is already in `pending_`.
    // The split exists so that handing the bytes over and waiting for the answer can be two
    // different calls: submit returns once the peer has the frame, and only await_result
    // blocks. Nothing else about a call moves -- the same slot, the same id, the same
    // deadline, the same cancel path.
    struct Submitted {
        std::uint64_t request_id = 0;
        std::shared_ptr<Pending> slot;
    };

    // Several calls share the connection: each registers its id, hands its frame to the loop and
    // then waits for its own slot to be filled by that thread's reader. This half only registers
    // and hands over; the wait lives in await_result.
    Expected<Submitted> submit_multiplexed(std::string_view service, std::string_view method,
                                           BufferView request, const codec::FrameMetadata& metadata,
                                           Clock::time_point deadline,
                                           std::vector<CompletionHook> hooks = {},
                                           AttemptReport* report = nullptr) {
        auto slot = std::make_shared<Pending>();
        slot->deadline = deadline;
        // Set before the slot is published: the loop may dispatch this id the moment the frame
        // reaches it, and a hook attached afterwards would be attached to a call that had
        // already finished.
        slot->hooks = std::move(hooks);

        // A compressed frame says so in its flags, and that flag can only be set once the answer
        // to the PING is in: a payload compressed for a server that never advertised the feature
        // is a protocol error the peer closes the connection over. A channel that installed a
        // compressor therefore waits for the handshake before it builds its frame, bounded by
        // this call's own deadline. A plain channel -- the default -- never waits here.
        if (compressor_ != nullptr) {
            const Expected<void> negotiated = await_ready(deadline);
            if (!negotiated) {
                return negotiated.error();
            }
        }

        // The id is minted and registered under the send lock, so the frame that carries it and
        // the table entry that expects it never disagree, and two calls never hand the loop
        // frames whose ids are out of order in the table.
        std::uint64_t request_id = 0;
        Buffer encoded;
        {
            std::lock_guard<std::mutex> send(send_mutex_);
            if (inflight_count() >= CLIENT_MAX_INFLIGHT_PER_CONNECTION) {
                return ErrorCode::RESOURCE_EXHAUSTED;
            }
            request_id = mint_request_id();
            codec::FrameHeader header;
            header.type = codec::MessageType::UNARY_REQUEST;
            header.request_id = request_id;
            // Compressed only when both sides agreed and the payload looks worth the call:
            // the estimator rules out the sizes and the shapes a compressor cannot improve,
            // and the size comparison below still decides. The uncompressed frame is what a
            // peer without the feature has always received, so this is invisible on the wire
            // for it.
            Buffer squeezed;
            BufferView payload = request;
            if (compression_agreed() && ::tinyrpc::compress::internal::worth_compressing(request)) {
                const Expected<void> compressed = compressor_->compress(request, squeezed);
                if (!compressed) {
                    return compressed.error();
                }
                if (squeezed.size() < request.size()) {
                    payload = squeezed.view();
                    header.flags |= static_cast<std::uint8_t>(codec::FrameFlags::COMPRESSED);
                }
            }
            const Expected<void> framed = codec::encode_frame(header, metadata, BufferView(service),
                                                              BufferView(method), payload, encoded);
            if (!framed) {
                return framed.error();
            }
            {
                std::lock_guard<std::mutex> lock(pending_mutex_);
                pending_.emplace(request_id, slot);
            }
            const Expected<void> posted = post_unary_frame(request_id, slot, std::move(encoded));
            if (!posted) {
                release(request_id);
                return posted.error();
            }
        }
        // Until the loop has handed the frame over, the caller has to assume it may have gone
        // out: that is the answer that only ever narrows what a retry may do. The exact value
        // lands in the report when the attempt ends (settle_report), which is when the retry
        // policy asks.
        if (report != nullptr) {
            report->frame_written = true;
        }
        return Submitted{request_id, std::move(slot)};
    }

    // Waits for the slot submit_multiplexed registered. Nothing is read here: the loop's reader
    // fills slots and bumps the generation, so a waiter only has to sleep on that counter.
    Expected<Buffer> await_result(const Submitted& submitted) {
        const std::uint64_t request_id = submitted.request_id;
        const std::shared_ptr<Pending>& slot = submitted.slot;
        const Clock::time_point deadline = slot->deadline;

        std::unique_lock<std::mutex> lock(pending_mutex_);
        for (;;) {
            // Read before the slot is looked at: a bump between the two would otherwise be a
            // wake-up this waiter never sees again.
            const std::uint64_t observed = progress_generation_;
            if (slot_done(slot)) {
                break;
            }
            if (!progress_.wait_until(lock, deadline, [this, observed] {
                    return progress_generation_ != observed;
                })) {
                if (slot_done(slot)) {
                    break;
                }
                lock.unlock();
                if (!abandon(request_id)) {
                    // The answer was taken off the wire while this call was giving up, so there
                    // is a result after all.
                    return finish(slot, take(slot));
                }
                return finish(slot, Expected<Buffer>(ErrorCode::CONNECTION_TIMEOUT));
            }
        }
        lock.unlock();
        return finish(slot, take(slot));
    }

    static bool slot_done(const std::shared_ptr<Pending>& slot) {
        std::lock_guard<std::mutex> lock(slot->mutex);
        return slot->done;
    }

    // The synchronous form: submit, then wait. It is what every existing caller and every
    // existing test already exercises, so the two halves above are covered by the whole
    // suite the moment this lands.
    Expected<Buffer> call_multiplexed(std::string_view service, std::string_view method,
                                      BufferView request, const codec::FrameMetadata& metadata,
                                      Clock::time_point deadline, AttemptReport* report = nullptr) {
        Expected<Submitted> submitted =
            submit_multiplexed(service, method, request, metadata, deadline, {}, report);
        if (!submitted) {
            return submitted.error();
        }
        const std::shared_ptr<Pending> slot = submitted.value().slot;
        Expected<Buffer> outcome = await_result(submitted.value());
        settle_report(slot, report);
        return outcome;
    }

    // Hands the report the two facts the attempt ended with: whether its frame reached the
    // connection, and the wait the answer suggested. The first is exact here and only here --
    // until the attempt ends the caller was told to assume the frame may have gone out. Read
    // under the slot's lock like every other field of it; a null report is the caller that does
    // not retry, which is most of them.
    static void settle_report(const std::shared_ptr<Pending>& slot, AttemptReport* report) {
        if (report == nullptr) {
            return;
        }
        std::lock_guard<std::mutex> lock(slot->mutex);
        report->frame_written = slot->frame_written.load(std::memory_order_acquire);
        report->server_hint_ms = slot->server_hint_ms;
    }

    Expected<Buffer> take(const std::shared_ptr<Pending>& slot) {
        std::lock_guard<std::mutex> lock(slot->mutex);
        // Copied out from under the slot's lock first: the transport failure is written by
        // another thread, and the local copy is what makes the check and the read the same
        // value.
        const std::optional<ErrorCode> failure = slot->error;
        if (failure.has_value()) {
            return *failure;
        }
        const Expected<void> status = check_status(slot->status);
        if (!status) {
            return status.error();
        }
        return std::move(slot->payload);
    }

    // Runs the hooks an asynchronous call left behind, exactly once, and hands the outcome
    // back. A synchronous call registered none, so this is the identity on that path.
    Expected<Buffer> finish(const std::shared_ptr<Pending>& slot, Expected<Buffer> outcome) {
        std::vector<CompletionHook> hooks;
        {
            std::lock_guard<std::mutex> lock(slot->mutex);
            hooks = std::move(slot->hooks);
        }
        run_completion_hooks(std::move(hooks), outcome);
        return outcome;
    }

    // The outcome of a call whose channel is gone by the time somebody collects its answer.
    // The teardown already failed the slot, and what is left here is the one thing that has
    // to happen anyway: an admission link that took a resource has to give it back, so the
    // hooks are moved out of the slot under its lock and run once with the error the call
    // ended with. Static because there is no core left to call.
    static Expected<Buffer> finish_orphaned(const std::shared_ptr<Pending>& slot) {
        std::vector<CompletionHook> hooks;
        {
            std::lock_guard<std::mutex> lock(slot->mutex);
            hooks = std::move(slot->hooks);
        }
        run_completion_hooks(std::move(hooks), Expected<Buffer>(ErrorCode::CONNECTION_CLOSED));
        return Expected<Buffer>(ErrorCode::CONNECTION_CLOSED);
    }

    // Ends a call whose future was destroyed: the id leaves the table, the peer is told to
    // stop working on it, and the admission hooks still run, because a link that took a
    // resource when it admitted the call has to give it back even when the caller walked away.
    void settle_abandoned(std::uint64_t request_id) {
        std::shared_ptr<Pending> slot;
        {
            std::lock_guard<std::mutex> lock(pending_mutex_);
            const auto found = pending_.find(request_id);
            if (found != pending_.end()) {
                slot = found->second;
            }
        }
        if (slot == nullptr) {
            return;
        }
        if (abandon(request_id)) {
            (void)finish(slot, Expected<Buffer>(ErrorCode::CONNECTION_TIMEOUT));
            return;
        }
        // The answer was taken off the wire in the moment the caller gave up, so there is a
        // result after all and the hooks deserve to see it rather than a timeout.
        (void)finish(slot, take(slot));
    }

    static std::future<Expected<Buffer>> ready_future(ErrorCode error) {
        std::promise<Expected<Buffer>> promise;
        promise.set_value(Expected<Buffer>(error));
        return promise.get_future();
    }

    bool compression_agreed() const noexcept {
        return compressor_ != nullptr && (peer_features() & compressor_->feature()) != 0U;
    }

    // Unpacks one compressed payload into `output`. A frame that arrives compressed from a
    // server that never advertised the feature is not a compression failure but a protocol
    // one: the peer did something it said it would not, and the connection is not worth
    // keeping.
    Expected<void> expand(const codec::Frame& frame, Buffer& output) const {
        if (!compression_agreed()) {
            TINYRPC_LOG_WARN("connection compressed request id=%llu without negotiating it",
                             frame.header.request_id);
            return ErrorCode::UNSUPPORTED_FRAME_TYPE;
        }
        const Expected<void> decompressed =
            compressor_->decompress(frame.payload, RPC_COMPRESSION_MAX_DECOMPRESSED_SIZE, output);
        if (!decompressed) {
            TINYRPC_LOG_WARN("connection sent an unreadable compressed payload for request id=%llu",
                             frame.header.request_id);
            return decompressed.error();
        }
        return make_ok();
    }

    // Compresses one stream message when both sides agreed and the payload is big enough
    // for the block to pay for itself. Returns true when `scratch` holds fewer bytes than
    // the plain message, so the caller only has to set the flag. A compressor that fails
    // leaves the message plain: the call still has to reach the peer.
    bool squeeze_stream_payload(BufferView payload, Buffer& scratch) const {
        if (!compression_agreed() || !::tinyrpc::compress::internal::worth_compressing(payload)) {
            return false;
        }
        if (!compressor_->compress(payload, scratch)) {
            return false;
        }
        return scratch.size() < payload.size();
    }

    ErrorCode dispatch(const codec::Frame& frame) {
        // Streaming frames belong to the streams on this connection, not to the request
        // slots: the id space is shared, the tables are not.
        if (frame.header.type == codec::MessageType::STREAM_MESSAGE ||
            frame.header.type == codec::MessageType::STREAM_END ||
            frame.header.type == codec::MessageType::STREAM_WINDOW_UPDATE) {
            return dispatch_stream_frame(frame);
        }
        if (frame.header.type != codec::MessageType::UNARY_RESPONSE) {
            TINYRPC_LOG_WARN("connection answered with frame type=%u while calls were in flight",
                             static_cast<unsigned>(frame.header.type));
            return ErrorCode::MALFORMED_FRAME;
        }
        std::shared_ptr<Pending> slot;
        {
            std::lock_guard<std::mutex> lock(pending_mutex_);
            const auto found = pending_.find(frame.header.request_id);
            if (found != pending_.end()) {
                slot = std::move(found->second);
                pending_.erase(found);
            } else if (cancelled_.erase(frame.header.request_id) != 0) {
                // The caller stopped waiting a moment ago, so this answer is late by
                // construction: dropping it keeps the connection usable for the calls
                // that are still waiting.
                return ErrorCode::OK;
            }
        }
        if (slot == nullptr) {
            TINYRPC_LOG_WARN("connection answered request id=%llu, which was never in flight",
                             frame.header.request_id);
            return ErrorCode::MALFORMED_FRAME;
        }
        // The answer is expanded here rather than in the waiter, so a waiter that wakes up
        // already owns plain bytes and the decompression cost lands on the reader thread
        // that already has the frame in hand.
        Buffer plain;
        if ((frame.header.flags & static_cast<std::uint8_t>(codec::FrameFlags::COMPRESSED)) != 0U) {
            const Expected<void> expanded = expand(frame, plain);
            if (!expanded) {
                {
                    std::lock_guard<std::mutex> lock(slot->mutex);
                    slot->done = true;
                    slot->error = expanded.error();
                }
                {
                    std::lock_guard<std::mutex> lock(pending_mutex_);
                    ++progress_generation_;
                }
                progress_.notify_all();
                return expanded.error();
            }
        }
        {
            std::lock_guard<std::mutex> lock(slot->mutex);
            slot->done = true;
            slot->status = frame.header.status;
            slot->server_hint_ms = frame.metadata.retry_hint_ms.value_or(0);
            if (plain.size() != 0) {
                slot->payload.append(plain.view());
            } else {
                slot->payload.append(frame.payload);
            }
        }
        {
            std::lock_guard<std::mutex> lock(pending_mutex_);
            ++progress_generation_;
        }
        progress_.notify_all();
        return ErrorCode::OK;
    }

    // Gives up on one call. Returns false when the answer was already taken off the
    // wire, which is the race between a deadline and a peer that answered just in time.
    bool abandon(std::uint64_t request_id) {
        {
            std::lock_guard<std::mutex> lock(pending_mutex_);
            const auto found = pending_.find(request_id);
            if (found == pending_.end()) {
                return false;
            }
            pending_.erase(found);
            const auto now = Clock::now();
            for (auto it = cancelled_.begin(); it != cancelled_.end();) {
                if (it->second <= now) {
                    it = cancelled_.erase(it);
                } else {
                    ++it;
                }
            }
            // The window covers twice the call budget: an answer that arrives later
            // than that belongs to a peer that ignores the deadline altogether, and the
            // stream is then broken rather than merely late.
            cancelled_[request_id] = now + std::chrono::milliseconds(2 * timeout_ms_);
        }
        cancel(request_id);
        return true;
    }

    // Tells the peer to stop working on a request nobody is waiting for. Best effort, and it
    // no longer has a failing side worth acting on: the frame goes through the loop, which
    // fails the whole connection if the write breaks, so a cancel that does not fit is a cancel
    // that ends here rather than a teardown the caller has to perform.
    void cancel(std::uint64_t request_id) noexcept {
        codec::FrameHeader header;
        header.type = codec::MessageType::STREAM_CANCEL;
        header.request_id = request_id;
        Buffer encoded;
        const Expected<void> framed =
            codec::encode_frame(header, BufferView{}, BufferView{}, BufferView{}, encoded);
        if (!framed) {
            return;
        }
        if (!post_frame(std::move(encoded))) {
            TINYRPC_LOG_DEBUG("cannot cancel request id=%llu: the channel has no loop",
                              static_cast<unsigned long long>(request_id));
        }
    }

    void release(std::uint64_t request_id) noexcept {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        pending_.erase(request_id);
    }

    // One frame of an open stream: a message for its queue, or the END that says how the
    // stream finished. A frame for an id that is no longer in the table is dropped, which
    // is what a peer that raced a local cancel produces.
    ErrorCode dispatch_stream_frame(const codec::Frame& frame) {
        std::shared_ptr<Stream::State> state;
        {
            std::lock_guard<std::mutex> lock(pending_mutex_);
            const auto found = streams_.find(frame.header.request_id);
            if (found == streams_.end()) {
                TINYRPC_LOG_DEBUG("connection sent a stream frame for id=%llu, which is not open",
                                  frame.header.request_id);
                return ErrorCode::OK;
            }
            state = found->second;
            if (frame.header.type == codec::MessageType::STREAM_END) {
                streams_.erase(found);
            }
        }
        if (frame.header.type == codec::MessageType::STREAM_WINDOW_UPDATE) {
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                state->credit_out += codec::decode_window_update(frame.payload);
            }
            // The sender is waiting in push(): wake it and let it look at the credit.
            {
                std::lock_guard<std::mutex> lock(pending_mutex_);
                ++progress_generation_;
            }
            progress_.notify_all();
            return ErrorCode::OK;
        }
        // A compressed message is expanded here, before it enters the queue: recv() then
        // only ever hands plain bytes, and the credit it returns counts those too, which
        // is what keeps the two sides' window accounting on the same unit.
        Buffer plain;
        BufferView body = frame.payload;
        if ((frame.header.flags & static_cast<std::uint8_t>(codec::FrameFlags::COMPRESSED)) != 0U) {
            if (frame.header.type != codec::MessageType::STREAM_MESSAGE) {
                TINYRPC_LOG_WARN("connection sent a compressed frame type=%u on a stream",
                                 static_cast<unsigned>(frame.header.type));
                return ErrorCode::MALFORMED_FRAME;
            }
            const Expected<void> expanded = expand(frame, plain);
            if (!expanded) {
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if (!state->failure.has_value()) {
                        state->failure = expanded.error();
                    }
                }
                {
                    std::lock_guard<std::mutex> lock(pending_mutex_);
                    ++progress_generation_;
                }
                progress_.notify_all();
                return expanded.error();
            }
            body = plain.view();
        }
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->failure.has_value() || state->input_closed) {
                return ErrorCode::OK;
            }
            if (frame.header.type == codec::MessageType::STREAM_END) {
                state->input_closed = true;
                const Expected<void> status = check_status(frame.header.status);
                if (!status) {
                    state->failure = status.error();
                }
            } else if (body.size() > 0) {
                state->incoming.emplace_back(body);
            }
        }
        {
            std::lock_guard<std::mutex> lock(pending_mutex_);
            ++progress_generation_;
        }
        progress_.notify_all();
        return ErrorCode::OK;
    }

    // Counts the open streams without taking the table lock twice.
    std::size_t stream_count() {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        return streams_.size();
    }

    void forget_stream(std::uint64_t request_id) {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        streams_.erase(request_id);
    }

    // Drops a stream from the table and tells the server to stop working on it. The local
    // state is marked first, so a frame that arrives in the meantime is ignored instead of
    // resurrecting a stream nobody reads.
    void cancel_stream(std::uint64_t request_id) {
        forget_stream(request_id);
        cancel(request_id);
    }

    // Sends one frame of a stream: a message or the END that half closes it. The frame is handed
    // to the loop in one piece, which is what keeps the ordering of a stream and the frames of
    // every other call on the same connection from interleaving their bytes.
    //
    // It answers whether the frame was handed over, not whether the peer has it: a stream whose
    // connection broke under it learns that from its own state, on the terms fail_all applies.
    Expected<void> send_stream_frame(codec::MessageType type, std::uint64_t request_id,
                                     BufferView payload, Clock::time_point deadline,
                                     std::uint8_t flags = 0) {
        (void)deadline;
        if (!connected()) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        codec::FrameHeader header;
        header.type = type;
        header.flags = flags;
        header.request_id = request_id;
        Buffer encoded;
        const Expected<void> framed =
            codec::encode_frame(header, BufferView{}, BufferView{}, payload, encoded);
        if (!framed) {
            return framed.error();
        }
        return post_frame(std::move(encoded));
    }

    // Waits for the connection to make progress, without reading for anyone: the loop's reader
    // appends to a stream's queue and bumps the generation, so a stream's caller only has to be
    // asleep on that counter when it happens.
    void wait_progress(Clock::time_point deadline) {
        std::unique_lock<std::mutex> lock(pending_mutex_);
        const std::uint64_t observed = progress_generation_;
        (void)progress_.wait_until(lock, deadline,
                                   [this, observed] { return progress_generation_ != observed; });
    }

    void fail_all(ErrorCode error) noexcept {
        std::unordered_map<std::uint64_t, std::shared_ptr<Pending>> failed;
        std::unordered_map<std::uint64_t, std::shared_ptr<Stream::State>> streams;
        {
            std::lock_guard<std::mutex> lock(pending_mutex_);
            failed.swap(pending_);
            streams.swap(streams_);
        }
        for (auto& entry : failed) {
            {
                std::lock_guard<std::mutex> lock(entry.second->mutex);
                if (entry.second->done) {
                    continue;
                }
                entry.second->done = true;
                entry.second->error = error;
            }
        }
        // Open streams die with the connection for the same reason: their reader has no
        // socket left to wait on, and telling them now beats each one finding out at its
        // own deadline.
        for (auto& entry : streams) {
            std::lock_guard<std::mutex> lock(entry.second->mutex);
            if (!entry.second->failure.has_value()) {
                entry.second->failure = error;
            }
        }
        {
            std::lock_guard<std::mutex> lock(pending_mutex_);
            ++progress_generation_;
        }
        progress_.notify_all();
    }

    // Inactive unless an exporter is attached, and inactive when the sampler drops
    // the trace. The ids are minted by the caller either way, because they are what the next
    // hop derives its own span and its parent link from.
    trace::Span begin_span(const codec::TraceId& trace_id, std::uint64_t span_id) const {
        if (exporter_ == nullptr) {
            return trace::Span{};
        }
        const bool sampled = sampler_ == nullptr ? true : sampler_->should_sample(trace_id);
        // The call this one continues is the parent, when this thread is inside a context of
        // the same trace; a call that starts a trace has none.
        return trace::Span(trace_id, span_id, trace::parent_span_for(trace_id), sampled);
    }

    // The client side of one hop. Recorded with the same ids the server will use, so
    // the two records line up in a collector and can be told apart by their kind.
    void export_span(const trace::Span& span, std::string_view service, std::string_view method,
                     const Expected<Buffer>& result) const {
        if (!span.sampled() || exporter_ == nullptr) {
            return;
        }
        const codec::RpcStatus status =
            result.has_value() ? codec::RpcStatus::OK : codec::to_rpc_status(result.error());
        exporter_->export_span(span.record(service, method, status, trace::SpanKind::CLIENT));
    }

    // Metadata for one request. The deadline is the absolute end of this call's
    // budget, so a request that sat in a queue on the way is recognized as stale
    // instead of getting a fresh full timeout on arrival.
    // The fields a caller may bring with the request. Everything the channel owns -- the
    // deadline it derives and the trace it was given -- stays as built; a field it does not own
    // travels through when the caller set it. One field today: the key a server dedups on.
    // What the caller put on this call, over what the connection would send by default.
    // Both fields are per request by nature: two calls riding one channel are two calls,
    // and the connection is not where either of them lives.
    static void take_carried(codec::FrameMetadata& metadata, const codec::FrameMetadata& carry) {
        if (carry.idempotency_key.has_value()) {
            metadata.idempotency_key = carry.idempotency_key;
        }
        if (carry.trace_id.has_value()) {
            metadata.trace_id = carry.trace_id;
        }
        if (carry.span_id.has_value()) {
            metadata.span_id = carry.span_id;
        }
    }

    codec::FrameMetadata call_metadata(std::uint32_t budget, const codec::TraceId& trace_id,
                                       std::uint64_t span_id) const {
        codec::FrameMetadata metadata;
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        const auto now_ms = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
        metadata.deadline_unix_ms = now_ms + budget;
        // Zero is what "none" looks like on the wire, so an untraced channel that was
        // never given a context adds nothing to the block. The two ids are decided
        // separately because a forwarded context may name a trace without naming a
        // span, and dropping the trace then would break the chain.
        if (trace_id != codec::TraceId{}) {
            metadata.trace_id = trace_id;
        }
        if (span_id != 0) {
            metadata.span_id = span_id;
        }
        return metadata;
    }

    static Expected<void> check_status(codec::RpcStatus status) {
        switch (status) {
            case codec::RpcStatus::OK:
                return make_ok();
            case codec::RpcStatus::INVALID_REQUEST:
                return ErrorCode::INVALID_ARGUMENT;
            case codec::RpcStatus::SERVICE_NOT_FOUND:
                return ErrorCode::SERVICE_NOT_FOUND;
            case codec::RpcStatus::METHOD_NOT_FOUND:
                return ErrorCode::METHOD_NOT_FOUND;
            case codec::RpcStatus::DEADLINE_EXCEEDED:
                return ErrorCode::DEADLINE_EXCEEDED;
            case codec::RpcStatus::OVERLOADED:
                return ErrorCode::OVERLOADED;
            case codec::RpcStatus::INTERNAL_ERROR:
                return ErrorCode::INTERNAL_ERROR;
            case codec::RpcStatus::NOT_SUPPORTED:
                return ErrorCode::NOT_SUPPORTED;
            case codec::RpcStatus::CANCELLED:
                return ErrorCode::RPC_CANCELLED;
            case codec::RpcStatus::UNAUTHENTICATED:
                return ErrorCode::UNAUTHENTICATED;
            case codec::RpcStatus::PERMISSION_DENIED:
                return ErrorCode::PERMISSION_DENIED;
            case codec::RpcStatus::RESOURCE_EXHAUSTED:
                return ErrorCode::RESOURCE_EXHAUSTED;
        }
        return ErrorCode::INTERNAL_ERROR;
    }

    // Feature bits the server advertised in the same answer as the version.
    std::uint32_t peer_features() const noexcept {
        std::lock_guard<std::mutex> guard(state_mutex_);
        return peer_features_;
    }

    // ---------------------------------------------------------------------------------
    // The loop's side of the channel.
    //
    // Everything below runs on the channel's own thread, with two exceptions that say so where
    // they are defined: post_frame() and post_unary_frame() are called by a caller and only hand
    // a frame over, and await_ready() is the one wait a caller performs. The connection they
    // drive is an event-loop object; the channel never touches a descriptor itself.
    // ---------------------------------------------------------------------------------

    // Where the connection is, as the loop sees it. Ready is the only state in which a frame may
    // be written; a state short of it either stages the frame or holds it back.
    enum class WireState { Idle, Connecting, Negotiating, Ready };

    // One frame a caller built that the loop has not written yet, because there was no
    // connection to write it on. The slot is what lets a flush skip a call that gave up while
    // its frame waited here.
    struct Staged {
        std::uint64_t request_id = 0;
        std::shared_ptr<Pending> slot;
        Buffer frame;
    };

    // The endpoint this channel drives, built on first use. Its loop is started by the caller that
    // needs it (`start()` before a first frame, `open()` to dial), so this path only owns the
    // lifetime -- the same shape the HTTP clients have, minus their per-request state.
    ::tinyrpc::net::internal::ClientEndpoint* ensure_endpoint() {
        ::tinyrpc::net::internal::ClientEndpoint* live =
            endpoint_live_.load(std::memory_order_acquire);
        if (live != nullptr) {
            return live;
        }
        std::lock_guard<std::mutex> lock(endpoint_mutex_);
        if (endpoint_ == nullptr) {
            // Constructed here rather than through make_unique: the owner half is inherited
            // privately, and the conversion to it has to happen in this class's own scope, which
            // is where this assignment is written.
            // NOLINTNEXTLINE(modernize-make-unique)
            auto endpoint = std::unique_ptr<::tinyrpc::net::internal::ClientEndpoint>(
                new ::tinyrpc::net::internal::ClientEndpoint(*this, resolver_, host_, port_));
            endpoint_live_.store(endpoint.get(), std::memory_order_release);
            endpoint_ = std::move(endpoint);
        }
        return endpoint_.get();
    }

    std::uint64_t mint_request_id() noexcept {
        return next_request_id_.fetch_add(1, std::memory_order_relaxed);
    }

    bool is_pending(std::uint64_t request_id) {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        return pending_.find(request_id) != pending_.end();
    }

    // Caller thread: hands one whole frame of a stream or a cancel over. False means there is no
    // loop to hand it to, which is the closed answer.
    //
    // A frame with no slot behind it is not staged: a connection that is not up is something the
    // stream already learns from its own state, and queueing a frame for a connection that may
    // be a different one by the time it comes up would put bytes where nothing asked for them.
    Expected<void> post_frame(Buffer frame) {
        ::tinyrpc::net::internal::ClientEndpoint* endpoint =
            endpoint_live_.load(std::memory_order_acquire);
        if (endpoint == nullptr) {
            // No attempt has ever run on this channel, so there is no wire for this frame to
            // follow: the answer is the one a frame dropped by a loop with no connection got.
            return make_ok();
        }
        return endpoint->run([this, endpoint, frame = std::move(frame)]() mutable {
            if (wire_ != WireState::Ready) {
                return;
            }
            write_on_loop(*endpoint, frame.view(), nullptr);
        });
    }

    // Caller thread: hands one unary frame over, with the slot its answer is expected in. The
    // loop writes it if the connection is up and stages it otherwise, so a call made on a fresh
    // channel does not wait here for a dial to finish.
    Expected<void> post_unary_frame(std::uint64_t request_id, const std::shared_ptr<Pending>& slot,
                                    Buffer frame) {
        ::tinyrpc::net::internal::ClientEndpoint* endpoint = ensure_endpoint();
        if (endpoint == nullptr) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        // The loop first, and only then the work: a frame posted before the loop ran would be a
        // task nothing executes.
        const Expected<void> started = endpoint->start();
        if (!started) {
            return started.error();
        }
        return endpoint->run(
            [this, endpoint, request_id, slot, frame = std::move(frame)]() mutable {
                if (!is_pending(request_id)) {
                    // Given up on between the post and this turn of the loop.
                    return;
                }
                if (wire_ == WireState::Ready) {
                    write_on_loop(*endpoint, frame.view(), slot);
                    return;
                }
                staged_.push_back(Staged{request_id, slot, std::move(frame)});
                start_connect(*endpoint);
            });
    }

    // Loop thread. One frame, written with the answer the connection gave it: a refusal here is
    // not retried inside the channel, because a backlog that is full or a stream that broke both
    // mean the calls riding on this connection cannot be answered on it.
    void write_on_loop(::tinyrpc::net::internal::ClientEndpoint& endpoint, BufferView bytes,
                       const std::shared_ptr<Pending>& slot) {
        const Expected<void> written = endpoint.write(bytes);
        if (!written) {
            // The backlog's own refusal, or a stream the write broke: either way this frame is
            // not going out, and the calls it belonged to cannot be answered on this connection.
            fail_wire(written.error());
            return;
        }
        if (slot != nullptr) {
            slot->frame_written.store(true, std::memory_order_release);
        }
    }

    // Loop thread. Brings a connection up if none is on its way. One attempt per endpoint at a
    // time: the endpoint numbers it and reports a failure by that number, and the next frame
    // starts a new one, which is what makes a retry reach a fresh socket.
    //
    // The channel's own budget is the deadline for reaching a peer: a caller's deadline is what
    // bounds its own wait, and this is what bounds the attempt when no caller is left waiting.
    void start_connect(::tinyrpc::net::internal::ClientEndpoint& endpoint) {
        if (wire_ != WireState::Idle) {
            return;
        }
        tinyrpc::tls::Assembly tls;
        tinyrpc::tls::Custom custom;
        {
            std::lock_guard<std::mutex> guard(setup_mutex_);
            tls = tls_;
            custom = custom_layer_;
        }
        wire_ = WireState::Connecting;
        ready_.store(false, std::memory_order_release);
        wire_down_.store(false, std::memory_order_release);
        wire_error_.store(static_cast<int>(ErrorCode::OK), std::memory_order_release);
        const Expected<void> started =
            endpoint.open(std::move(tls), std::move(custom), timeout_ms_);
        if (!started) {
            fail_wire(started.error());
        }
    }

    // Loop thread. Writes what was staged while there was no connection, in the order the callers
    // handed it over. A call that gave up in the meantime is skipped: its frame would be answered
    // with an id nobody expects, which the peer would rightly call a protocol error.
    void flush_staged_on_loop() {
        std::deque<Staged> staged;
        staged.swap(staged_);
        ::tinyrpc::net::internal::ClientEndpoint* endpoint =
            endpoint_live_.load(std::memory_order_acquire);
        for (Staged& entry : staged) {
            if (!is_pending(entry.request_id)) {
                continue;
            }
            if (endpoint == nullptr || wire_ != WireState::Ready) {
                // The connection went away mid-flush: put back what is still wanted so the next
                // one carries it.
                if (is_pending(entry.request_id)) {
                    staged_.push_back(std::move(entry));
                }
                continue;
            }
            const Expected<void> written = endpoint->write(entry.frame.view());
            if (!written) {
                fail_wire(written.error());
                return;
            }
            entry.slot->frame_written.store(true, std::memory_order_release);
        }
    }

    // Lets go of the connection without destroying it on its own stack: a ClientConnection calls
    // its handler from inside itself, so a callback that ends the connection hands the object to
    // Loop thread. Ends the endpoint's attempt if it is still live. The connection itself is the
    // endpoint's to give back -- it unregisters the descriptor now and destroys the object on a
    // later turn of the loop -- so what is left here is only the decision: no attempt may be left
    // standing after the channel has walked away from it.
    void retire_wire_on_loop() {
        ::tinyrpc::net::internal::ClientEndpoint* endpoint =
            endpoint_live_.load(std::memory_order_acquire);
        if (endpoint == nullptr) {
            return;
        }
        if (endpoint->state() == ::tinyrpc::net::internal::ClientConnection::State::Closed) {
            return;
        }
        endpoint->close();
    }

    // Loop thread. Ends the current attempt. What waited on it is failed with the reason, and the
    // channel is Idle again, which is what lets the next frame dial.
    void fail_wire(ErrorCode reason) {
        const ErrorCode reported = reason == ErrorCode::OK ? ErrorCode::CONNECTION_CLOSED : reason;
        TINYRPC_LOG_WARN("channel %s:%u ended its connection: %s", host_.c_str(), port_,
                         std::string(tinyrpc::to_string(reported)).c_str());
        // Idle first: closing the endpoint below reports the ending back through
        // on_endpoint_closed(), and that report has to find the channel already past this attempt.
        wire_ = WireState::Idle;
        staged_.clear();
        inbound_.clear();
        ping_id_ = 0;
        ready_.store(false, std::memory_order_release);
        wire_down_.store(true, std::memory_order_release);
        wire_error_.store(static_cast<int>(reported), std::memory_order_release);
        {
            std::lock_guard<std::mutex> guard(state_mutex_);
            negotiated_version_.reset();
            // The features were negotiated with the connection that just went away.
            peer_features_ = 0;
        }
        retire_wire_on_loop();
        fail_all(reported);
    }

    // Caller thread. Only a stream needs this: a unary call hands its frame over and lets its own
    // slot deadline bound the wait, so its submit never blocks on a dial.
    Expected<void> await_ready(Clock::time_point deadline) {
        ::tinyrpc::net::internal::ClientEndpoint* endpoint = ensure_endpoint();
        if (endpoint == nullptr) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        const Expected<void> started = endpoint->start();
        if (!started) {
            return started.error();
        }
        // A channel whose first act is a stream has no frame to post, and the endpoint only dials
        // when it is told to.
        (void)endpoint->run([this, endpoint]() {
            if (wire_ == WireState::Idle) {
                start_connect(*endpoint);
            }
        });
        std::unique_lock<std::mutex> lock(pending_mutex_);
        for (;;) {
            const std::uint64_t observed = progress_generation_;
            if (ready_.load(std::memory_order_acquire)) {
                return make_ok();
            }
            if (wire_down_.load(std::memory_order_acquire)) {
                return static_cast<ErrorCode>(wire_error_.load(std::memory_order_acquire));
            }
            if (!progress_.wait_until(lock, deadline, [this, observed] {
                    return progress_generation_ != observed;
                })) {
                return ErrorCode::CONNECTION_TIMEOUT;
            }
        }
    }

    // The handshake finished: the PING goes out immediately, because nothing may travel before
    // the version is known and the answer is what every caller is waiting for.
    void on_endpoint_ready(::tinyrpc::net::internal::ClientEndpoint& endpoint) override {
        if (wire_ != WireState::Connecting) {
            // An attempt this channel has already walked away from: nothing may travel on it, and
            // the offer below would be answering a connection that is not this channel's any more.
            return;
        }
        wire_ = WireState::Negotiating;
        constexpr codec::ProtocolVersionRange local{RPC_PROTOCOL_VERSION_MIN,
                                                    RPC_PROTOCOL_VERSION_MAX};
        // The offer carries the feature bits this channel can handle, so the server knows before
        // it writes an answer which payloads will be readable. A channel with no compressor
        // advertises nothing and receives plain payloads.
        codec::Negotiation proposal;
        proposal.range = local;
        proposal.features = compressor_ != nullptr ? compressor_->feature() : 0U;
        std::uint8_t offer[RPC_PING_PAYLOAD_SIZE];
        codec::encode_negotiation(proposal, offer);

        const std::uint64_t request_id = mint_request_id();
        codec::FrameHeader header;
        header.type = codec::MessageType::PING;
        header.request_id = request_id;
        Buffer encoded;
        const Expected<void> framed = codec::encode_frame(
            header, BufferView{}, BufferView{}, BufferView(offer, sizeof(offer)), encoded);
        if (!framed) {
            fail_wire(framed.error());
            return;
        }
        ping_id_ = request_id;
        const Expected<void> written = endpoint.write(encoded.view());
        if (!written) {
            fail_wire(written.error());
        }
    }

    void on_endpoint_readable(::tinyrpc::net::internal::ClientEndpoint& endpoint) override {
        if (wire_ == WireState::Idle) {
            return;
        }
        std::uint8_t chunk[4096];
        for (;;) {
            const IoResult got = endpoint.read(MutableBufferView(chunk, sizeof(chunk)));
            if (got.ok() && got.bytes > 0) {
                inbound_.append(chunk, static_cast<std::size_t>(got.bytes));
                continue;
            }
            if (got.interrupted()) {
                continue;
            }
            if (got.peer_closed()) {
                // Everything the peer wrote is already in inbound_, and a close can be seen in
                // the same readable turn as the last bytes of an answer: a frame that arrived
                // whole just before the close is still an answer, so it is handed over before
                // the connection is declared over.
                drain_on_loop();
                if (wire_ != WireState::Idle) {
                    fail_wire(ErrorCode::CONNECTION_CLOSED);
                }
                return;
            }
            if (got.would_block() || (got.ok() && got.bytes == 0)) {
                break;
            }
            fail_wire(ErrorCode::IO_ERROR);
            return;
        }
        drain_on_loop();
    }

    // The endpoint's own deadline check, on its clock: it already expired the connection before
    // asking, so the channel has nothing of its own to end here. A call's budget is the caller's,
    // and it is what bounds the wait in await_ready() rather than anything on this thread.
    void on_endpoint_tick(::tinyrpc::net::internal::ClientEndpoint& endpoint,
                          std::uint64_t now_ms) override {
        (void)endpoint;
        (void)now_ms;
    }

    void on_endpoint_closed(::tinyrpc::net::internal::ClientEndpoint& endpoint,
                            ErrorCode reason) override {
        (void)endpoint;
        if (wire_ == WireState::Idle) {
            // The channel ended this attempt itself -- fail_wire() or close() -- and this is the
            // endpoint reporting the same ending back. Everything it would do here is done.
            return;
        }
        fail_wire(reason);
    }

    // Reads every whole frame the socket has handed over, in order, and hands each to its owner.
    void drain_on_loop() {
        for (;;) {
            if (inbound_.size() < RPC_FRAME_HEADER_SIZE) {
                return;
            }
            const Expected<codec::FrameHeader> header = codec::decode_frame_header(inbound_.view());
            if (!header.has_value()) {
                if (header.error() == ErrorCode::TRUNCATED) {
                    // A header that carries a checksum is longer than the fixed part, so a read
                    // can leave it a few bytes short: that is a frame still arriving.
                    return;
                }
                fail_wire(header.error());
                return;
            }
            if (inbound_.size() < header->frame_size) {
                return;
            }
            const Expected<codec::Frame> frame = codec::decode_frame(*header, inbound_.view());
            if (!frame.has_value()) {
                fail_wire(frame.error());
                return;
            }
            inbound_.consume(frame->header.frame_size);
            const ErrorCode outcome = frame->header.type == codec::MessageType::PING
                                          ? accept_negotiation(*frame)
                                          : dispatch(*frame);
            if (outcome != ErrorCode::OK) {
                fail_wire(outcome);
                return;
            }
        }
    }

    // The answer to this connection's PING: the peer's range, and what both sides derive from it.
    ErrorCode accept_negotiation(const codec::Frame& frame) {
        if (wire_ != WireState::Negotiating || frame.header.request_id != ping_id_) {
            TINYRPC_LOG_WARN("channel %s:%u answered a protocol offer it was not given",
                             host_.c_str(), port_);
            return ErrorCode::MALFORMED_FRAME;
        }
        ping_id_ = 0;
        if (frame.header.status != codec::RpcStatus::OK) {
            TINYRPC_LOG_WARN("server %s:%u rejected protocol %u..%u (status=%u)", host_.c_str(),
                             port_, RPC_PROTOCOL_VERSION_MIN, RPC_PROTOCOL_VERSION_MAX,
                             static_cast<unsigned>(frame.header.status));
            return ErrorCode::UNSUPPORTED_VERSION;
        }
        const Expected<codec::Negotiation> remote = codec::decode_negotiation(frame.payload);
        if (!remote) {
            return remote.error();
        }
        constexpr codec::ProtocolVersionRange local{RPC_PROTOCOL_VERSION_MIN,
                                                    RPC_PROTOCOL_VERSION_MAX};
        if (!codec::ranges_overlap(remote->range, local)) {
            return ErrorCode::UNSUPPORTED_VERSION;
        }
        {
            std::lock_guard<std::mutex> guard(state_mutex_);
            negotiated_version_ = codec::negotiated_version(remote->range, local);
            // Kept even when this channel has no compressor: the bits describe the peer, and a
            // later set_compressor() on a reconnect reads them again from a fresh answer.
            peer_features_ = remote->features;
        }
        wire_ = WireState::Ready;
        ready_.store(true, std::memory_order_release);
        wire_down_.store(false, std::memory_order_release);
        bump_progress();
        TINYRPC_LOG_DEBUG("channel negotiated protocol version %u with %s:%u",
                          static_cast<unsigned>(negotiated_version().value_or(0)), host_.c_str(),
                          port_);
        flush_staged_on_loop();
        return ErrorCode::OK;
    }

    void bump_progress() {
        {
            std::lock_guard<std::mutex> lock(pending_mutex_);
            ++progress_generation_;
        }
        progress_.notify_all();
    }

    std::string host_;
    std::uint16_t port_ = 0;
    std::uint32_t timeout_ms_ = CLIENT_DEFAULT_REQUEST_TIMEOUT_MS;
    // Guards what the negotiation agreed. Held for a copy, never across a call into the loop.
    mutable std::mutex state_mutex_;
    std::optional<std::uint16_t> negotiated_version_;
    // Feature bits the server advertised in the same answer.
    std::uint32_t peer_features_ = 0;
    // When a factory is installed it builds the stream a connection crosses; with none the
    // socket itself is the stream. Guarded by setup_mutex_ and read once per attempt, so a
    // change reaches the next connection rather than the one in flight.
    std::mutex setup_mutex_;
    std::function<std::unique_ptr<Transport>(FdGuard)> transport_factory_;
    // The [tls] section as handed over, and the record layer handed over directly. At most one of
    // them governs a connection, which `resolve_tls` enforces when the connection is attempted.
    tinyrpc::tls::Assembly tls_;
    tinyrpc::tls::Custom custom_layer_;
    // One resolution table for every connection this channel opens; AsyncLookup asks it off the
    // loop, on its workers.
    tinyrpc::Resolver resolver_;

    // The endpoint this channel drives: its loop, its one connection per attempt, and the rule
    // for giving a connection back from inside its own callback. Built on first use and joined
    // after the last connection is released. endpoint_live_ is the same pointer for the paths that
    // run on that thread and cannot take endpoint_mutex_ to ask.
    std::mutex endpoint_mutex_;
    std::unique_ptr<::tinyrpc::net::internal::ClientEndpoint> endpoint_;
    std::atomic<::tinyrpc::net::internal::ClientEndpoint*> endpoint_live_{nullptr};

    // ---- written by the loop, read from wherever the flag is asked ----
    std::atomic<bool> ready_{false};
    std::atomic<bool> wire_down_{false};
    std::atomic<int> wire_error_{static_cast<int>(ErrorCode::OK)};

    // ---- loop thread only ----
    WireState wire_ = WireState::Idle;
    std::deque<Staged> staged_;
    Buffer inbound_;
    std::uint64_t ping_id_ = 0;

    // ---- shared with the caller threads ----
    std::atomic<std::uint64_t> next_request_id_{1};
    // Payload compressor, null when this channel travels plain. Shared because a process
    // keeps one for every channel it opens.
    std::shared_ptr<const codec::Compressor> compressor_;
    std::optional<codec::TraceId> trace_id_;
    std::optional<std::uint64_t> span_id_;
    std::shared_ptr<trace::Sampler> sampler_;
    std::shared_ptr<trace::Exporter> exporter_;

    // Guards the id a frame carries together with the table entry that expects the answer, so
    // neither exists without the other. Always taken before pending_mutex_, never after it.
    std::mutex send_mutex_;
    // The calls in flight, and the ids that were given up on recently enough that their
    // answer is expected to arrive anyway.
    mutable std::mutex pending_mutex_;
    // Bumped whenever the loop fills a slot or ends a connection, so a waiter re-checks its slot
    // instead of sleeping until its deadline with an answer already in hand.
    std::condition_variable progress_;
    std::uint64_t progress_generation_ = 0;
    std::unordered_map<std::uint64_t, std::shared_ptr<Pending>> pending_;
    // The streams this channel has open, keyed like pending_ because the two share the id
    // space: one call, one id, one entry in exactly one of the two tables.
    std::unordered_map<std::uint64_t, std::shared_ptr<Stream::State>> streams_;
    std::unordered_map<std::uint64_t, Clock::time_point> cancelled_;
    // The links every call runs through, replaced whole rather than edited in place so a
    // call reads one consistent chain.
    mutable std::mutex interceptors_mutex_;
    std::shared_ptr<const InterceptorChain> interceptors_;
};

}  // namespace detail

TINYRPC_CORE_INLINE RpcChannel::Stream::Stream(Stream&& other) noexcept
    : channel_(other.channel_), state_(std::move(other.state_)) {
    other.channel_ = nullptr;
}
TINYRPC_CORE_INLINE RpcChannel::Stream& RpcChannel::Stream::operator=(Stream&& other) noexcept {
    if (this != &other) {
        cancel();
        channel_ = other.channel_;
        state_ = std::move(other.state_);
        other.channel_ = nullptr;
    }
    return *this;
}
TINYRPC_CORE_INLINE RpcChannel::Stream::~Stream() {
    cancel();
}
TINYRPC_CORE_INLINE Expected<void> RpcChannel::Stream::send(BufferView payload) {
    return push(codec::MessageType::STREAM_MESSAGE, payload);
}
TINYRPC_CORE_INLINE Expected<void> RpcChannel::Stream::finish() {
    return push(codec::MessageType::STREAM_END, BufferView{});
}
TINYRPC_CORE_INLINE Expected<bool> RpcChannel::Stream::recv(Buffer& out) {
    if (channel_ == nullptr || state_ == nullptr) {
        return ErrorCode::CONNECTION_CLOSED;
    }
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(state_->mutex);
            if (!state_->incoming.empty()) {
                out = std::move(state_->incoming.front());
                state_->incoming.pop_front();
                std::uint32_t credit = 0;
                if (state_->flow_controlled) {
                    state_->consumed_in += out.size();
                    if (state_->consumed_in >= RPC_STREAM_WINDOW_BYTES / 2) {
                        credit = static_cast<std::uint32_t>(state_->consumed_in);
                        state_->consumed_in = 0;
                    }
                }
                const std::uint64_t request_id = state_->request_id;
                const Clock::time_point deadline = state_->deadline;
                // The update leaves after the lock is dropped: a write must not
                // happen while the reader and the sender share this mutex.
                lock.unlock();
                if (credit != 0) {
                    std::uint8_t bytes[RPC_STREAM_WINDOW_UPDATE_PAYLOAD_SIZE];
                    codec::encode_window_update(credit, bytes);
                    (void)channel_->send_stream_frame(codec::MessageType::STREAM_WINDOW_UPDATE,
                                                      request_id, BufferView(bytes, sizeof(bytes)),
                                                      deadline, 0);
                }
                return true;
            }
            // Copied out from under the lock so the check and the read are the same
            // value, the way the blocking calls already do it.
            const std::optional<ErrorCode> failure = state_->failure;
            if (failure.has_value()) {
                return *failure;
            }
            if (state_->input_closed) {
                return false;
            }
        }
        if (Clock::now() >= state_->deadline) {
            return ErrorCode::DEADLINE_EXCEEDED;
        }
        channel_->wait_progress(state_->deadline);
    }
}
TINYRPC_CORE_INLINE void RpcChannel::Stream::cancel() {
    if (channel_ == nullptr || state_ == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->failure.has_value() || (state_->input_closed && state_->output_closed)) {
            return;
        }
        state_->failure = ErrorCode::RPC_CANCELLED;
    }
    channel_->cancel_stream(state_->request_id);
}
TINYRPC_CORE_INLINE std::uint64_t RpcChannel::Stream::request_id() const noexcept {
    return state_ == nullptr ? 0 : state_->request_id;
}
TINYRPC_CORE_INLINE std::optional<ErrorCode> RpcChannel::Stream::failure() const {
    if (state_ == nullptr) {
        return ErrorCode::CONNECTION_CLOSED;
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->failure;
}
TINYRPC_CORE_INLINE bool RpcChannel::Stream::input_closed() const {
    if (state_ == nullptr) {
        return true;
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->input_closed;
}
TINYRPC_CORE_INLINE RpcChannel::Stream::Stream(detail::RpcChannelCore* channel,
                                               std::shared_ptr<State> state)
    : channel_(channel), state_(std::move(state)) {}
TINYRPC_CORE_INLINE Expected<void> RpcChannel::Stream::push(codec::MessageType type,
                                                            BufferView payload) {
    if (channel_ == nullptr || state_ == nullptr) {
        return ErrorCode::CONNECTION_CLOSED;
    }
    if (payload.size() > RPC_FRAME_MAX_PAYLOAD_SIZE) {
        return ErrorCode::LIMIT_EXCEEDED;
    }
    std::uint64_t request_id = 0;
    Clock::time_point deadline;
    {
        std::unique_lock<std::mutex> lock(state_->mutex);
        // Copied out from under the lock so the check and the read are the same
        // value, the way the blocking calls already do it.
        const std::optional<ErrorCode> failure = state_->failure;
        if (failure.has_value()) {
            return *failure;
        }
        if (state_->output_closed) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        request_id = state_->request_id;
        deadline = state_->deadline;
        // Wait for credit instead of handing the server more than it said it can
        // take. Reading continues while this waits, because the loop serves
        // whoever is holding the reader: that is how the credit arrives.
        while (type == codec::MessageType::STREAM_MESSAGE && state_->flow_controlled &&
               payload.size() > state_->credit_out &&
               state_->credit_out != RPC_STREAM_WINDOW_BYTES) {
            ++state_->stalls;
            lock.unlock();
            if (Clock::now() >= deadline) {
                return ErrorCode::DEADLINE_EXCEEDED;
            }
            channel_->wait_progress(deadline);
            lock.lock();
            const std::optional<ErrorCode> failure = state_->failure;
            if (failure.has_value()) {
                return *failure;
            }
            if (state_->output_closed) {
                return ErrorCode::INVALID_ARGUMENT;
            }
        }
        if (type == codec::MessageType::STREAM_MESSAGE && state_->flow_controlled) {
            state_->credit_out =
                payload.size() >= state_->credit_out ? 0 : state_->credit_out - payload.size();
        }
        if (type == codec::MessageType::STREAM_END) {
            state_->output_closed = true;
        }
    }
    // The credit charged above counted the plain bytes, which is the unit the
    // server credits back; squeezing them changes only how they travel.
    Buffer squeezed;
    BufferView wire = payload;
    std::uint8_t flags = 0;
    if (type == codec::MessageType::STREAM_MESSAGE &&
        channel_->squeeze_stream_payload(payload, squeezed)) {
        wire = squeezed.view();
        flags = static_cast<std::uint8_t>(codec::FrameFlags::COMPRESSED);
    }
    return channel_->send_stream_frame(type, request_id, wire, deadline, flags);
}

TINYRPC_CORE_INLINE RpcChannel::RpcChannel(std::string host, std::uint16_t port,
                                           std::uint32_t timeout_ms)
    : core_(std::make_shared<detail::RpcChannelCore>(std::move(host), port, timeout_ms)) {}
TINYRPC_CORE_INLINE RpcChannel::~RpcChannel() {
    close();
}
TINYRPC_CORE_INLINE Expected<Buffer> RpcChannel::call(std::string_view service,
                                                      std::string_view method, BufferView request,
                                                      std::uint32_t timeout_ms) {
    return core_->call(service, method, request, timeout_ms);
}
TINYRPC_CORE_INLINE Expected<Buffer> RpcChannel::call(std::string_view service,
                                                      std::string_view method, BufferView request,
                                                      std::uint32_t timeout_ms,
                                                      const codec::FrameMetadata& carry,
                                                      AttemptReport* report) {
    return core_->call(service, method, request, timeout_ms, carry, report);
}
TINYRPC_CORE_INLINE std::future<Expected<Buffer>> RpcChannel::call_async(std::string_view service,
                                                                         std::string_view method,
                                                                         BufferView request,
                                                                         std::uint32_t timeout_ms) {
    return core_->call_async(service, method, request, timeout_ms);
}
TINYRPC_CORE_INLINE std::future<Expected<Buffer>> RpcChannel::call_async(
    std::string_view service, std::string_view method, BufferView request, std::uint32_t timeout_ms,
    const codec::FrameMetadata& carry, AttemptReport* report) {
    return core_->call_async(service, method, request, timeout_ms, carry, report);
}
TINYRPC_CORE_INLINE void RpcChannel::set_trace_pipeline(
    std::shared_ptr<trace::Sampler> sampler, std::shared_ptr<trace::Exporter> exporter) noexcept {
    core_->set_trace_pipeline(std::move(sampler), std::move(exporter));
}
TINYRPC_CORE_INLINE bool RpcChannel::tracing() const noexcept {
    return core_->tracing();
}
TINYRPC_CORE_INLINE void RpcChannel::close() noexcept {
    core_->close();
}
TINYRPC_CORE_INLINE void RpcChannel::set_trace_context(codec::TraceId trace_id,
                                                       std::uint64_t span_id) noexcept {
    core_->set_trace_context(trace_id, span_id);
}
TINYRPC_CORE_INLINE void RpcChannel::clear_trace_context() noexcept {
    core_->clear_trace_context();
}
TINYRPC_CORE_INLINE void RpcChannel::set_trace_context(
    const codec::FrameMetadata& metadata) noexcept {
    core_->set_trace_context(metadata);
}
TINYRPC_CORE_INLINE void RpcChannel::set_transport_factory(
    std::function<std::unique_ptr<Transport>(FdGuard)> factory) {
    core_->set_transport_factory(std::move(factory));
}
TINYRPC_CORE_INLINE void RpcChannel::set_tls(tinyrpc::tls::Assembly assembly) {
    core_->set_tls(std::move(assembly));
}
TINYRPC_CORE_INLINE bool RpcChannel::connected() const noexcept {
    return core_->connected();
}
TINYRPC_CORE_INLINE std::size_t RpcChannel::inflight_count() const noexcept {
    return core_->inflight_count();
}
TINYRPC_CORE_INLINE bool RpcChannel::peer_closed() noexcept {
    return core_->peer_closed();
}
TINYRPC_CORE_INLINE std::optional<std::uint16_t> RpcChannel::negotiated_version() const noexcept {
    return core_->negotiated_version();
}
TINYRPC_CORE_INLINE const std::string& RpcChannel::host() const noexcept {
    return core_->host();
}
TINYRPC_CORE_INLINE std::uint16_t RpcChannel::port() const noexcept {
    return core_->port();
}
TINYRPC_CORE_INLINE void RpcChannel::set_interceptors(InterceptorChain chain) {
    core_->set_interceptors(std::move(chain));
}
TINYRPC_CORE_INLINE std::shared_ptr<const InterceptorChain> RpcChannel::interceptors() const {
    return core_->interceptors();
}
TINYRPC_CORE_INLINE void RpcChannel::set_compressor(
    std::shared_ptr<const codec::Compressor> compressor) noexcept {
    core_->set_compressor(std::move(compressor));
}
TINYRPC_CORE_INLINE bool RpcChannel::compression_active() const noexcept {
    return core_->compression_active();
}
TINYRPC_CORE_INLINE Expected<RpcChannel::Stream> RpcChannel::open_stream(std::string_view service,
                                                                         std::string_view method,
                                                                         BufferView first,
                                                                         std::uint32_t timeout_ms) {
    return core_->open_stream(service, method, first, timeout_ms);
}

// NOLINTEND(misc-definitions-in-headers)
}  // namespace tinyrpc::rpc
