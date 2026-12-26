// Implementation of RpcChannel and its stream handle.
//
// The public header declares the surface and owns a pointer to RpcChannelCore;
// the socket, pending-call and trace machinery lives here, compiled once by
// src/rpc/rpc_channel.cpp for the archive build and inlined in header-only mode.
#include <cerrno>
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

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/compress/internal/estimator.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/detail/core_inline.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/socket.hpp"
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
class RpcChannelCore : public std::enable_shared_from_this<RpcChannelCore> {
public:
    using Clock = RpcChannel::Clock;
    using Stream = RpcChannel::Stream;
    friend class RpcChannel::Stream;

    explicit RpcChannelCore(std::string host, std::uint16_t port,
                            std::uint32_t timeout_ms = CLIENT_DEFAULT_REQUEST_TIMEOUT_MS)
        : host_(std::move(host)), port_(port), timeout_ms_(timeout_ms) {}

    RpcChannelCore(const RpcChannelCore&) = delete;
    RpcChannelCore& operator=(const RpcChannelCore&) = delete;

    ~RpcChannelCore() {
        // A future still out there finds nothing to upgrade rather than a flag beside a
        // pointer that may already be freed: the state is shared, and both the collector
        // and the abandon path upgrade a weak reference to it.
        close();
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

    // Tears the connection down. Safe to call from any thread and from any of the paths
    // below: it takes only the connection's own lock, and never one that the caller might
    // already hold, so a failure discovered mid-send or mid-read can close without
    // unwinding first.
    //
    // The read buffer is deliberately left alone. It is owned by whoever holds the read
    // role, and the next connect throws it away; clearing it here would put a second lock
    // into a function that has to be callable from everywhere.
    void close() noexcept {
        {
            std::lock_guard<std::mutex> guard(state_mutex_);
            // The transport goes first: it owns the descriptor when a factory built one, and
            // releasing it is what makes a reader blocked on the old stream come back.
            transport_.reset();
            socket_.reset();
            negotiated_version_.reset();
            // The features were negotiated with the socket that just went away.
            peer_features_ = 0;
        }
        // Everyone still waiting is waiting on a socket that no longer exists, so they
        // are failed here rather than each discovering it at its own deadline.
        fail_all(ErrorCode::CONNECTION_CLOSED);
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
            std::lock_guard<std::mutex> guard(connect_mutex_);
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
        std::lock_guard<std::mutex> guard(connect_mutex_);
        if (tls_.enabled() || transport_factory_ != nullptr) {
            close();
        }
        tls_ = std::move(assembly);
    }

    bool connected() const noexcept { return is_valid_native_socket(connection().fd); }

    // Reads nothing and takes nothing, so it is safe on a channel another thread is using: a
    // peek cannot consume a byte, and a readiness check with no timeout cannot wait. An empty
    // answer that arrives as an error rather than as end of file means somebody else was faster
    // (the byte is still there for them), and the peer is alive.
    bool peer_closed() {
        const Connection io = connection();
        if (!is_valid_native_socket(io.fd)) {
            return false;
        }
        if (wait_socket_ready(io.fd, true, false, 0) <= 0) {
            return false;
        }
        std::uint8_t byte = 0;
        const std::ptrdiff_t peeked = peek_socket(io.fd, &byte, 1);
        if (peeked > 0) {
            return false;
        }
        if (peeked == 0) {
            return true;
        }
        const int error = ::tinyrpc::net::internal::last_socket_error();
        return !socket_error_would_block(error) && !socket_error_interrupted(error);
    }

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

    // One open stream, as the caller sees it. The same shape as the server's handle: shared
    // state plus the channel that fills it, because the thread that receives a message is
    // not the thread that waits for it in recv().
    //
    // A stream borrows its channel: it must not outlive it. Closing the channel fails every

    // Opens a stream. `first`, when it carries bytes, rides along with the START frame so a
    // caller that opens with a request needs one round trip instead of two. `timeout_ms` of
    // zero means the channel's default, and it bounds the whole stream: the server arms its
    // own timer from the same value, so both sides give up at the same moment.
    Expected<Stream> open_stream(std::string_view service, std::string_view method,
                                 BufferView first = BufferView{}, std::uint32_t timeout_ms = 0) {
        const std::uint32_t budget = timeout_ms == 0 ? timeout_ms_ : timeout_ms;
        const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(budget);
        {
            std::lock_guard<std::mutex> connect(connect_mutex_);
            const Expected<void> connected = ensure_connected(deadline);
            if (!connected) {
                return connected.error();
            }
            const Expected<std::uint16_t> negotiated = ensure_negotiated(deadline);
            if (!negotiated) {
                return negotiated.error();
            }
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
            const std::uint64_t request_id = next_request_id_++;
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
            const Expected<void> sent = send_all(encoded.view(), deadline);
            if (!sent) {
                // A half written START leaves the connection unusable for everyone, which
                // is what close() says: not just this stream is lost.
                forget_stream(request_id);
                close();
                return sent.error();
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

        // Connecting is still the caller's thread doing it: a channel that has never been
        // used has no socket for a future to wait on, and a dial that fails has to fail where
        // the caller can see it rather than inside a deferred wait.
        {
            std::lock_guard<std::mutex> connect(connect_mutex_);
            const Expected<void> connected = ensure_connected(deadline);
            if (!connected) {
                run_completion_hooks(std::move(hooks), Expected<Buffer>(connected.error()));
                return ready_future(connected.error());
            }
            const Expected<std::uint16_t> negotiated = ensure_negotiated(deadline);
            if (!negotiated) {
                run_completion_hooks(std::move(hooks), Expected<Buffer>(negotiated.error()));
                return ready_future(negotiated.error());
            }
        }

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
        // collects the future, and a channel already reads for every call in flight, so the
        // collector of one answer drives all the others. No pool, no detach, no thread to
        // join -- the same reason the synchronous path has none.
        // Weakly, so this future never keeps a socket alive for a reader nobody is waiting
        // for: a channel that dies before its answer is collected fails the call, on the
        // terms its teardown already applied to the slot, instead of being read through
        // after it is gone.
        return std::async(
            std::launch::deferred, [weak = weak_from_this(), request_id, slot, lifetime, report]() {
                const std::shared_ptr<RpcChannelCore> core = weak.lock();
                if (core == nullptr) {
                    lifetime->settled.store(true, std::memory_order_release);
                    return finish_orphaned(slot);
                }
                Expected<Buffer> outcome = core->await_result(Submitted{request_id, slot});
                core->take_server_hint(slot, report);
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
        const auto transmit = [&](const codec::FrameMetadata& framed) -> Expected<Buffer> {
            {
                // One thread connects and negotiates; the rest wait and find both done.
                std::lock_guard<std::mutex> connect(connect_mutex_);
                const Expected<void> connected = ensure_connected(deadline);
                if (!connected) {
                    return connected.error();
                }
                const Expected<std::uint16_t> negotiated = ensure_negotiated(deadline);
                if (!negotiated) {
                    return negotiated.error();
                }
            }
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

    // Several calls share the connection: each registers its id, writes its frame and
    // then waits for its own slot to be filled by whoever is reading. This half only
    // registers and writes; the wait lives in await_result.
    Expected<Submitted> submit_multiplexed(std::string_view service, std::string_view method,
                                           BufferView request, const codec::FrameMetadata& metadata,
                                           Clock::time_point deadline,
                                           std::vector<CompletionHook> hooks = {},
                                           AttemptReport* report = nullptr) {
        auto slot = std::make_shared<Pending>();
        slot->deadline = deadline;
        // Set before the slot is published: a reader may dispatch this id the moment the
        // frame is on the wire, and a hook attached afterwards would be attached to a call
        // that had already finished.
        slot->hooks = std::move(hooks);

        // The id is minted and registered inside the send lock, so no answer can be
        // read for an id the table does not know yet, and two calls never interleave
        // their bytes on the socket.
        std::uint64_t request_id = 0;
        {
            std::lock_guard<std::mutex> send(send_mutex_);
            if (inflight_count() >= CLIENT_MAX_INFLIGHT_PER_CONNECTION) {
                return ErrorCode::RESOURCE_EXHAUSTED;
            }
            request_id = next_request_id_++;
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
            Buffer encoded;
            const Expected<void> framed = codec::encode_frame(header, metadata, BufferView(service),
                                                              BufferView(method), payload, encoded);
            if (!framed) {
                return framed.error();
            }
            {
                std::lock_guard<std::mutex> lock(pending_mutex_);
                pending_.emplace(request_id, slot);
            }
            const Expected<void> sent = send_all(encoded.view(), deadline);
            if (!sent) {
                // A short write leaves a half frame on the wire: the stream is gone for
                // every call on it, not just this one.
                release(request_id);
                close();
                return sent.error();
            }
            // The whole frame is on the socket: from here the peer may run it, and only a
            // caller that declared a repeat safe may send it again.
            if (report != nullptr) {
                report->frame_written = true;
            }
        }

        return Submitted{request_id, std::move(slot)};
    }

    // Waits for the slot submit_multiplexed registered, reading for every other call in
    // flight while it does.
    Expected<Buffer> await_result(const Submitted& submitted) {
        const std::uint64_t request_id = submitted.request_id;
        const std::shared_ptr<Pending>& slot = submitted.slot;
        const Clock::time_point deadline = slot->deadline;

        for (;;) {
            {
                std::lock_guard<std::mutex> lock(slot->mutex);
                if (slot->done) {
                    break;
                }
            }
            if (Clock::now() >= deadline) {
                if (!abandon(request_id)) {
                    // The answer was taken off the wire while this call was giving up,
                    // so there is a result after all.
                    continue;
                }
                return finish(slot, Expected<Buffer>(ErrorCode::CONNECTION_TIMEOUT));
            }
            // Whoever wins the read lock reads for everyone; the others wait on their
            // own slot instead of polling the socket, which is what keeps a connection
            // to one reader without a read thread of its own.
            if (read_for_everyone()) {
                continue;
            }
            // Any progress on the connection wakes the waiters, not just the answer of
            // this call: the caller that held the read lock may have finished and
            // returned, and an answer already sitting in the socket then needs somebody
            // to take the lock. Waiting on a generation counter is what keeps the reader
            // role moving between callers instead of dying with the first one to finish.
            std::unique_lock<std::mutex> lock(pending_mutex_);
            const std::uint64_t observed = progress_generation_;
            progress_.wait_until(lock, deadline,
                                 [this, observed] { return progress_generation_ != observed; });
        }
        return finish(slot, take(slot));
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
        take_server_hint(slot, report);
        return outcome;
    }

    // Hands the report what the answer suggested about waiting. Read once the answer is in, and
    // under the slot's lock like every other field of it; a null report is the caller that does
    // not retry, which is most of them.
    static void take_server_hint(const std::shared_ptr<Pending>& slot, AttemptReport* report) {
        if (report == nullptr) {
            return;
        }
        std::lock_guard<std::mutex> lock(slot->mutex);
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

    // Reads at most one frame and hands it to its waiter. OK means there is nothing
    // left to do here: a frame was dispatched, or nothing arrived before the earliest
    // deadline of the calls in flight. `handed_over` separates the two, because only the
    // first one says the peer may have more to send right behind it. Anything but OK ends
    // the stream for all of them.
    ErrorCode pump_once(bool& handed_over) {
        handed_over = false;
        std::uint8_t chunk[4096];
        for (;;) {
            if (incoming_.size() >= RPC_FRAME_HEADER_SIZE) {
                const Expected<codec::FrameHeader> header =
                    codec::decode_frame_header(incoming_.view());
                if (header.has_value() && incoming_.size() >= header->frame_size) {
                    const Expected<codec::Frame> frame =
                        codec::decode_frame(*header, incoming_.view());
                    if (!frame.has_value()) {
                        return frame.error();
                    }
                    const ErrorCode delivered = dispatch(frame.value());
                    incoming_.consume(frame.value().header.frame_size);
                    handed_over = true;
                    return delivered;
                }
                // A header that carries a checksum is longer than the fixed part, so a read
                // can leave it four bytes short: that is a frame still arriving, and the next
                // read finishes it.
                if (!header.has_value() && header.error() != ErrorCode::TRUNCATED) {
                    return header.error();
                }
            }
            const std::ptrdiff_t received = read_some(chunk, sizeof(chunk));
            if (received > 0) {
                incoming_.append(chunk, static_cast<std::size_t>(received));
                continue;
            }
            if (received == 0) {
                return ErrorCode::CONNECTION_CLOSED;
            }
            const int read_error = ::tinyrpc::net::internal::last_socket_error();
            if (socket_error_interrupted(read_error)) {
                continue;
            }
            if (socket_error_would_block(read_error)) {
                if (!wait_for(POLLIN, wakeup_deadline())) {
                    return ErrorCode::OK;
                }
                continue;
            }
            TINYRPC_LOG_DEBUG("channel read failed: socket_error=%d", read_error);
            return ErrorCode::IO_ERROR;
        }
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

    // Tells the peer to stop working on a request nobody is waiting for. Best effort on
    // the writing side, fatal on the failing side: a cancel that half fits into the
    // socket leaves the stream unusable for everyone else, and a silently corrupted
    // connection is worse than a closed one the pool can replace.
    void cancel(std::uint64_t request_id) noexcept {
        std::lock_guard<std::mutex> send(send_mutex_);
        if (!connected()) {
            return;
        }
        codec::FrameHeader header;
        header.type = codec::MessageType::STREAM_CANCEL;
        header.request_id = request_id;
        Buffer encoded;
        const Expected<void> framed =
            codec::encode_frame(header, BufferView{}, BufferView{}, BufferView{}, encoded);
        if (!framed) {
            return;
        }
        const Expected<void> sent =
            send_all(encoded.view(), Clock::now() + std::chrono::milliseconds(timeout_ms_));
        if (!sent) {
            TINYRPC_LOG_WARN("cannot cancel request id=%llu: %s", request_id,
                             std::string(tinyrpc::to_string(sent.error())).c_str());
            close();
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

    // Sends one frame of a stream: a message or the END that half closes it. Same rule as
    // every other write on this channel: one frame at a time, under the send lock.
    Expected<void> send_stream_frame(codec::MessageType type, std::uint64_t request_id,
                                     BufferView payload, Clock::time_point deadline,
                                     std::uint8_t flags = 0) {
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
        std::lock_guard<std::mutex> send(send_mutex_);
        if (!connected()) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        return send_all(encoded.view(), deadline);
    }

    // Reads for whoever is waiting, or waits for the thread that holds the read lock to make
    // progress. One connection has one reader at a time, the same rule the blocking calls
    // follow, so a stream needs no reader thread of its own.
    void pump_or_wait(Clock::time_point deadline) {
        std::unique_lock<std::mutex> reader(read_mutex_, std::try_to_lock);
        if (reader.owns_lock()) {
            bool handed_over = false;
            const ErrorCode outcome = pump_once(handed_over);
            reader.unlock();
            if (outcome != ErrorCode::OK) {
                fail_all(outcome);
                close();
            }
            return;
        }
        std::unique_lock<std::mutex> lock(pending_mutex_);
        const std::uint64_t observed = progress_generation_;
        progress_.wait_until(lock, deadline,
                             [this, observed] { return progress_generation_ != observed; });
    }

    // True while some call is still waiting for its answer. Streams are left out on purpose:
    // their caller is the reader, so it gets the lock back as soon as it has one frame to
    // look at, and keeping it longer would only stop it from sending.
    bool calls_are_waiting() {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        return !pending_.empty();
    }

    // Reads for everyone, and reports whether this caller got the reader role at all. Unlike
    // a stream, a caller that waits has nobody to hand the socket to: its answer arrives on
    // a thread it does not control, and the callers still waiting are asleep on the
    // generation counter. The role is therefore kept across a run of handed-over frames
    // while other calls are waiting -- a reader that walked away right after handing one
    // answer over left the next one sitting in the socket until a deadline expired.
    bool read_for_everyone() {
        std::unique_lock<std::mutex> reader(read_mutex_, std::try_to_lock);
        if (!reader.owns_lock()) {
            return false;
        }
        ErrorCode outcome = ErrorCode::OK;
        for (;;) {
            bool handed_over = false;
            outcome = pump_once(handed_over);
            if (outcome != ErrorCode::OK || !handed_over || !calls_are_waiting()) {
                break;
            }
        }
        reader.unlock();
        if (outcome != ErrorCode::OK) {
            fail_all(outcome);
            close();
        }
        return true;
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

    // The latest moment the reader has to be back: the first deadline of the calls it
    // is reading for, capped at the default budget so an idle connection still checks
    // in. Deadlines already in the past are skipped, because the call they belong to is
    // waking up to abandon itself and polling for it here would only spin.
    Clock::time_point wakeup_deadline() {
        const auto now = Clock::now();
        Clock::time_point earliest = now + std::chrono::milliseconds(timeout_ms_);
        {
            std::lock_guard<std::mutex> lock(pending_mutex_);
            for (const auto& entry : pending_) {
                const Clock::time_point deadline = entry.second->deadline;
                if (deadline > now && deadline < earliest) {
                    earliest = deadline;
                }
            }
        }
        return earliest;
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

    // One frame read off the socket: the status the peer answered with and the
    // payload, already copied out of the receive buffer.
    struct Incoming {
        codec::RpcStatus status = codec::RpcStatus::OK;
        Buffer payload;
    };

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

    static int remaining_ms(Clock::time_point deadline) noexcept {
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (remaining <= 0) {
            return 0;
        }
        return remaining > 1000 ? 1000 : static_cast<int>(remaining);
    }

    // What the next syscall on this connection should use: the stream that owns the
    // descriptor, or the descriptor itself when no factory is installed.
    //
    // Copied out under the connection's lock and used after it is released, because the
    // caller is about to block in a read or a write and `close()` may run meanwhile on
    // another thread. The shared_ptr is what keeps the stream alive for the duration of
    // that syscall: resetting the member no longer frees anything a caller is standing on,
    // which is the whole reason it is not a unique_ptr.
    struct Connection {
        std::shared_ptr<Transport> transport;
        NativeSocket fd = INVALID_NATIVE_SOCKET;
    };

    Connection connection() const noexcept {
        std::lock_guard<std::mutex> guard(state_mutex_);
        Connection snapshot;
        snapshot.transport = transport_;
        snapshot.fd = transport_ != nullptr ? transport_->fd() : socket_.get();
        return snapshot;
    }

    // The descriptor the stream reads from: the socket itself until a transport owns it.
    NativeSocket channel_fd() const noexcept { return connection().fd; }

    std::uint32_t peer_features() const noexcept {
        std::lock_guard<std::mutex> guard(state_mutex_);
        return peer_features_;
    }

    std::ptrdiff_t read_some(std::uint8_t* destination, std::size_t capacity) {
        const Connection io = connection();
        if (io.transport != nullptr) {
            return io.transport->read(MutableBufferView(destination, capacity));
        }
        return recv_socket(io.fd, destination, capacity);
    }

    std::ptrdiff_t write_some(BufferView data) {
        const Connection io = connection();
        if (io.transport != nullptr) {
            return io.transport->write(data);
        }
        return send_socket(io.fd, data.data(), data.size());
    }

    // Waits briefly for anything that could move a record layer: readable (a handshake
    // flight or a record) or writable (room for a held record). False means the deadline
    // ran out or the socket is broken.
    bool wait_for_progress(Clock::time_point deadline) {
        if (remaining_ms(deadline) == 0) {
            return false;
        }
        const int ready = wait_socket_ready(channel_fd(), true, true, 5);
        if (ready < 0) {
            return false;
        }
        return remaining_ms(deadline) != 0;
    }

    bool wait_for(short events, Clock::time_point deadline) {
        for (;;) {
            const int timeout = remaining_ms(deadline);
            if (timeout == 0) {
                return false;
            }
            const int ready =
                wait_socket_ready(channel_fd(), events == POLLIN, events == POLLOUT, timeout);
            if (ready > 0) {
                return true;
            }
            if (ready == 0 ||
                !socket_error_interrupted(::tinyrpc::net::internal::last_socket_error())) {
                return false;
            }
        }
    }

    Expected<void> ensure_connected(Clock::time_point deadline) {
        if (connected()) {
            return make_ok();
        }
        const int timeout = remaining_ms(deadline);
        if (timeout == 0) {
            return ErrorCode::CONNECTION_TIMEOUT;
        }
        auto connected_socket = connect_tcp(host_, port_, static_cast<std::uint32_t>(timeout));
        if (!connected_socket) {
            TINYRPC_LOG_WARN("cannot connect to %s:%u: %s", host_.c_str(), port_,
                             std::string(tinyrpc::to_string(connected_socket.error())).c_str());
            return connected_socket.error();
        }
        socket_ = std::move(connected_socket.value());
        incoming_.clear();
        // Where this connection's record layer comes from: the assembly installed on the channel,
        // or a factory handed over directly. Asked per connect rather than cached, so a reload
        // reaches the next connection -- and refused before anything is sent when the two sources
        // disagree or the assembly was built for another peer.
        const auto wired = resolve_tls(tls_, custom_layer_, tls::Endpoint::connect(host_));
        if (!wired) {
            TINYRPC_LOG_ERROR("channel cannot dial %s:%u: %s", host_.c_str(), port_,
                              std::string(tinyrpc::to_string(wired.error())).c_str());
            return wired.error();
        }
        if (wired.value() != nullptr) {
            // Ownership of the descriptor moves into the stream. A factory that cannot build
            // one has already closed it, so the channel reports the connection as failed
            // rather than retrying a socket that no longer exists.
            //
            // Built before the connection lock is taken: a factory performs a handshake, and
            // a teardown on another thread must not wait behind it to release a stream it is
            // about to replace anyway.
            std::shared_ptr<Transport> built = (*wired.value())(std::move(socket_));
            if (built == nullptr || !is_valid_native_socket(built->fd())) {
                TINYRPC_LOG_WARN("the transport factory returned no stream for %s:%u",
                                 host_.c_str(), port_);
                return ErrorCode::CONNECTION_CLOSED;
            }
            std::lock_guard<std::mutex> guard(state_mutex_);
            transport_ = std::move(built);
        }
        TINYRPC_LOG_DEBUG("channel connected to %s:%u", host_.c_str(), port_);
        return make_ok();
    }

    Expected<void> send_all(BufferView data, Clock::time_point deadline) {
        std::size_t offset = 0;
        // The stream this frame travels on, held for the whole write: the sender is the
        // only writer, but a read failure on another thread may close the connection
        // between two chunks, and the snapshot is what makes the rest of this frame a
        // short write on a stream that is still alive rather than a use of one that is not.
        const Connection io = connection();
        while (offset < data.size()) {
            const std::ptrdiff_t sent = write_some(data.subview(offset));
            if (sent > 0) {
                offset += static_cast<std::size_t>(sent);
                continue;
            }
            if (sent == 0 && io.transport == nullptr) {
                return ErrorCode::IO_ERROR;  // send() returning 0 on a socket means the peer is
                                             // gone
            }
            const int send_error = sent < 0 ? ::tinyrpc::net::internal::last_socket_error() : 0;
            if (sent < 0 && socket_error_interrupted(send_error)) {
                continue;
            }
            if (sent == 0 || (sent < 0 && socket_error_would_block(send_error))) {
                if (io.transport != nullptr) {
                    // A record layer accepts nothing until its handshake finished, and what
                    // it needs then is the peer's flight, not writability. Waiting on
                    // POLLOUT alone would return instantly every time and burn the whole
                    // deadline spinning; waiting on both with a short cap keeps the loop
                    // moving without turning it into a busy wait.
                    if (!wait_for_progress(deadline)) {
                        return ErrorCode::CONNECTION_TIMEOUT;
                    }
                    continue;
                }
                if (!wait_for(POLLOUT, deadline)) {
                    return ErrorCode::CONNECTION_TIMEOUT;
                }
                continue;
            }
            TINYRPC_LOG_DEBUG("channel write failed: socket_error=%d pending=%zu", send_error,
                              data.size() - offset);
            return ErrorCode::IO_ERROR;
        }
        // The backlog is empty, but a record layer may still hold ciphertext. write(empty)
        // is how the seam asks it to flush, and waiting on POLLOUT is what makes progress
        // when the socket is full.
        for (;;) {
            if (io.transport == nullptr || io.transport->pending_output() == 0) {
                return make_ok();
            }
            const std::ptrdiff_t flushed = io.transport->write(BufferView{});
            if (flushed > 0) {
                continue;
            }
            const int flush_error = flushed < 0 ? ::tinyrpc::net::internal::last_socket_error() : 0;
            if (flushed < 0 && socket_error_interrupted(flush_error)) {
                continue;
            }
            if (flushed < 0 && !socket_error_would_block(flush_error)) {
                return ErrorCode::IO_ERROR;
            }
            if (!wait_for(POLLOUT, deadline)) {
                return ErrorCode::CONNECTION_TIMEOUT;
            }
        }
    }

    // One PING per connection: the client offers the range it speaks and the
    // server answers with its own. Both sides derive the version from the ranges,
    // so the answer stays valid if either side later speaks several versions.
    // Every failure here closes the socket: nothing can be sent before the
    // version is known.
    Expected<std::uint16_t> ensure_negotiated(Clock::time_point deadline) {
        if (const std::optional<std::uint16_t> agreed = negotiated_version(); agreed.has_value()) {
            return *agreed;
        }
        constexpr codec::ProtocolVersionRange local{RPC_PROTOCOL_VERSION_MIN,
                                                    RPC_PROTOCOL_VERSION_MAX};
        // The offer carries the feature bits this channel can handle, so the server knows
        // before it writes an answer which payloads will be readable. A channel with no
        // compressor advertises nothing and receives plain payloads.
        codec::Negotiation proposal;
        proposal.range = local;
        proposal.features = compressor_ != nullptr ? compressor_->feature() : 0U;
        std::uint8_t offer[RPC_PING_PAYLOAD_SIZE];
        codec::encode_negotiation(proposal, offer);

        const std::uint64_t request_id = next_request_id_++;
        codec::FrameHeader header;
        header.type = codec::MessageType::PING;
        header.request_id = request_id;

        Buffer encoded;
        const Expected<void> framed = codec::encode_frame(
            header, BufferView{}, BufferView{}, BufferView(offer, sizeof(offer)), encoded);
        if (!framed) {
            return framed.error();
        }
        const Expected<void> sent = send_all(encoded.view(), deadline);
        if (!sent) {
            close();
            return sent.error();
        }

        Expected<Incoming> answer = receive_frame(codec::MessageType::PING, request_id, deadline);
        if (!answer) {
            close();
            return answer.error();
        }
        if (answer->status != codec::RpcStatus::OK) {
            TINYRPC_LOG_WARN("server %s:%u rejected protocol %u..%u (status=%u)", host_.c_str(),
                             port_, local.min, local.max, static_cast<unsigned>(answer->status));
            close();
            return ErrorCode::UNSUPPORTED_VERSION;
        }
        const Expected<codec::Negotiation> remote =
            codec::decode_negotiation(answer->payload.view());
        if (!remote) {
            close();
            return remote.error();
        }
        if (!codec::ranges_overlap(remote->range, local)) {
            close();
            return ErrorCode::UNSUPPORTED_VERSION;
        }
        std::uint16_t agreed = 0;
        {
            // Published under the connection lock: close() clears both from another thread,
            // and a reader must see the version and the feature bits as one answer.
            std::lock_guard<std::mutex> guard(state_mutex_);
            negotiated_version_ = codec::negotiated_version(remote->range, local);
            // Kept even when this channel has no compressor: the bits describe the peer, and
            // a later set_compressor() on a reconnect reads them again from a fresh answer.
            peer_features_ = remote->features;
            agreed = *negotiated_version_;
        }
        TINYRPC_LOG_DEBUG("channel negotiated protocol version %u with %s:%u", agreed,
                          host_.c_str(), port_);
        return agreed;
    }

    Expected<Incoming> receive_frame(codec::MessageType expected, std::uint64_t request_id,
                                     Clock::time_point deadline) {
        std::uint8_t chunk[4096];
        for (;;) {
            const auto decoded = codec::decode_frame(incoming_.view());
            if (decoded.has_value()) {
                const codec::Frame& frame = decoded.value();
                if (frame.header.type != expected) {
                    return ErrorCode::MALFORMED_FRAME;
                }
                if (frame.header.request_id != request_id) {
                    TINYRPC_LOG_WARN("response request id=%llu does not match %llu",
                                     frame.header.request_id, request_id);
                    return ErrorCode::MALFORMED_FRAME;
                }
                Incoming incoming;
                incoming.status = frame.header.status;
                incoming.payload.append(frame.payload);
                incoming_.consume(frame.encoded.size());
                return incoming;
            }
            if (decoded.error() != ErrorCode::TRUNCATED) {
                return decoded.error();
            }

            const std::ptrdiff_t received = read_some(chunk, sizeof(chunk));
            if (received > 0) {
                incoming_.append(chunk, static_cast<std::size_t>(received));
                continue;
            }
            if (received == 0) {
                return ErrorCode::CONNECTION_CLOSED;
            }
            const int read_error = ::tinyrpc::net::internal::last_socket_error();
            if (socket_error_interrupted(read_error)) {
                continue;
            }
            if (socket_error_would_block(read_error)) {
                if (!wait_for(POLLIN, deadline)) {
                    return ErrorCode::CONNECTION_TIMEOUT;
                }
                continue;
            }
            TINYRPC_LOG_DEBUG("channel frame read failed: socket_error=%d", read_error);
            return ErrorCode::IO_ERROR;
        }
    }

    std::string host_;
    std::uint16_t port_ = 0;
    std::uint32_t timeout_ms_ = CLIENT_DEFAULT_REQUEST_TIMEOUT_MS;
    // Guards what is true of the connection as a whole: the descriptor, the stream that owns
    // it, and what the handshake agreed. Held for a pointer copy, never across a syscall, so
    // a teardown on one thread does not wait for a read on another -- and a read does not
    // wait for a teardown. The I/O itself is serialized by send_mutex_ and read_mutex_; this
    // one answers the different question of what the connection *is* at the moment a path
    // picks it up.
    mutable std::mutex state_mutex_;
    FdGuard socket_;
    // When a factory is installed it takes the descriptor at connect time and every read
    // and write below goes through it; with none the socket itself is the stream.
    std::function<std::unique_ptr<Transport>(FdGuard)> transport_factory_;

    // The [tls] section as handed over, and the record layer handed over directly. At most one of
    // them governs a connection, which `resolve_tls` enforces when the connection is attempted.
    tinyrpc::tls::Assembly tls_;
    tinyrpc::tls::Custom custom_layer_;
    // Shared rather than unique: a read or a write takes a reference and blocks in a syscall
    // with it, while another thread may already be tearing the connection down. Ownership
    // alone would make that teardown a use-after-free waiting for a slow peer.
    std::shared_ptr<Transport> transport_;
    Buffer incoming_;
    std::uint64_t next_request_id_ = 1;
    std::optional<std::uint16_t> negotiated_version_;
    // Feature bits the server advertised in the same answer.
    std::uint32_t peer_features_ = 0;
    // Payload compressor, null when this channel travels plain. Shared because a process
    // keeps one for every channel it opens.
    std::shared_ptr<const codec::Compressor> compressor_;
    std::optional<codec::TraceId> trace_id_;
    std::optional<std::uint64_t> span_id_;
    std::shared_ptr<trace::Sampler> sampler_;
    std::shared_ptr<trace::Exporter> exporter_;

    // Guards a whole frame on the socket together with the id it carries, so an id is
    // never published before its bytes are written whole. Always taken before
    // pending_mutex_, never after it.
    std::mutex send_mutex_;
    // The calls in flight, and the ids that were given up on recently enough that their
    // answer is expected to arrive anyway.
    mutable std::mutex pending_mutex_;
    // Bumped whenever the connection makes progress, so a waiter re-checks the read lock
    // instead of sleeping until its deadline with an answer already in the socket.
    std::condition_variable progress_;
    std::uint64_t progress_generation_ = 0;
    std::unordered_map<std::uint64_t, std::shared_ptr<Pending>> pending_;
    // The streams this channel has open, keyed like pending_ because the two share the id
    // space: one call, one id, one entry in exactly one of the two tables.
    std::unordered_map<std::uint64_t, std::shared_ptr<Stream::State>> streams_;
    std::unordered_map<std::uint64_t, Clock::time_point> cancelled_;
    // Elects the single reader of incoming_ per frame. Held only while that reader is
    // inside pump_once, so it is a turnstile rather than a gate on the connection.
    std::mutex read_mutex_;
    // Keeps one thread in connect and negotiation, so a burst of first calls on a fresh
    // channel does not send one PING per caller.
    std::mutex connect_mutex_;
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
        channel_->pump_or_wait(state_->deadline);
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
        // take. Reading continues while this waits, because pump_or_wait serves
        // whoever is holding the reader: that is how the credit arrives.
        while (type == codec::MessageType::STREAM_MESSAGE && state_->flow_controlled &&
               payload.size() > state_->credit_out &&
               state_->credit_out != RPC_STREAM_WINDOW_BYTES) {
            ++state_->stalls;
            lock.unlock();
            if (Clock::now() >= deadline) {
                return ErrorCode::DEADLINE_EXCEEDED;
            }
            channel_->pump_or_wait(deadline);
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
