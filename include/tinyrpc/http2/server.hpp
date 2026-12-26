#ifndef TINYRPC_HTTP2_SERVER_HPP
#define TINYRPC_HTTP2_SERVER_HPP

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>  // IWYU pragma: keep
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/concurrency/thread_pool.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/governance/edge_policy.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/internal/frame.hpp"
#include "tinyrpc/http2/internal/grpc_compression.hpp"
#include "tinyrpc/http2/internal/grpc_timeout.hpp"
#include "tinyrpc/http2/internal/headers.hpp"
#include "tinyrpc/http2/internal/hpack.hpp"
#include "tinyrpc/idl/message_stream.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/acceptor.hpp"
#include "tinyrpc/net/internal/periodic_timer.hpp"
#include "tinyrpc/net/internal/reactor_io_driver.hpp"
#include "tinyrpc/net/io_driver.hpp"
#include "tinyrpc/net/listener.hpp"
#include "tinyrpc/net/reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/tls/alpn.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/net/tls/resolve.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc::http2 {

// A gRPC endpoint over HTTP/2, so that grpcurl, Envoy and every cross-language client can
// call into a tinyrpc service.
//
// The connection side is h2c: the client preface followed by frames, with our SETTINGS
// sent as soon as the socket is accepted. Behind TLS the connection is admitted only when the
// handshake settled on `h2`; a plaintext connection negotiated nothing and is taken on prior
// knowledge. A port that mixes HTTP/1 and HTTP/2 is still not a configuration this server
// claims to handle -- `http::ProtocolMux` is what decides between them per connection.
//
// What a call looks like: HEADERS naming `:path /service/method` and
// `content-type: application/grpc`, one DATA frame carrying the length prefixed message,
// then our reply -- HEADERS, one DATA with the length prefixed message, and a trailing
// HEADERS with `grpc-status`. A call refused before it produces a message answers
// Trailers-Only, one HEADERS frame carrying the status and END_STREAM.
//
// Flow control is real in both directions. We return the window we consume for every DATA
// frame, and replies larger than the peer's window are held per stream until WINDOW_UPDATE
// arrives, so a compliant client sees a well behaved sender rather than a burst it has to
// reset. Handlers run on the reactor thread and must not block: this is a bridge onto an
// in-process service, not a queue with a thread pool behind it.

// One gRPC stream, as the route that answers it sees it.
//
// The four operations are `idl::MessageStream`'s, because a stream in this library is those four
// and nothing else, and because the same handle then plugs into `RpcServer` the way a native
// stream does. What this class adds is the transport's own two facts: whether the peer is done
// sending, and whether the call was cancelled.
//
// recv() blocks until a message, a clean half-close or a failure arrives. That is the reason a
// streaming route must run on the handler pool: the reactor hands each message over and the
// handler consumes it on a worker, exactly as an asynchronous handler runs there.
//
// One settlement, and it is the first caller's: send() after finish(), a second finish(), or a
// write after the peer reset the stream all answer with an error instead of a second END.
class GrpcStream final : public idl::MessageStream {
public:
    // Shared with the connection, not owned by it: a handler parked in recv() outlives a stream
    // the peer reset, and must be woken rather than left holding a pointer into a erased map.
    struct State;

    explicit GrpcStream(std::shared_ptr<State> state);

    Expected<bool> recv(Buffer& out) override;

    // Queues one message. The bytes are framed here, so a handler never spells a prefix.
    Expected<void> send(BufferView payload) override;

    Expected<void> finish() override;

    Expected<void> fail(ErrorCode error) override;

    // The peer said it is done sending. A handler that reads in a loop sees it from recv();
    // one that is about to write asks here.
    bool peer_finished() const;

    // The call ended without its handler finishing it: the peer reset the stream, the deadline
    // passed, or the connection closed. The first reason is the one reported: a stream the peer
    // reset is then erased, and that erasure must not relabel the reset.
    bool cancelled() const;

    // The steady clock instant this call must be over by, 0 when it has none. A streaming call
    // obeys its caller's `grpc-timeout` exactly as a unary one does, and a handler that wants to
    // stop before the endpoint stops it for it reads the same instant here.
    std::uint64_t deadline_ms() const noexcept;

    // The shape the route declared for this method. A handler cannot make it wrong by reading it,
    // and the endpoint has already refused the shapes this handle could not honor.
    GrpcMethodKind kind() const noexcept;

    const std::string& path() const noexcept;

    std::uint32_t stream_id() const noexcept;

    const std::vector<std::pair<std::string, std::string>>& metadata() const noexcept;

    // The handler is handing this stream to code that will end it later -- an RPC worker, say --
    // so returning from the handler must not end it. Whoever adopts it owns that verdict, and
    // the endpoint keeps its hands off: one stream, one end.
    void adopt();

    bool adopted() const noexcept;

private:
    Expected<void> end_with(ErrorCode error);

    std::shared_ptr<State> state_;
};

// The shared half: the queue the reactor fills, the callbacks it installs for the two writes a
// handler can make, and the one lock both sides take.
//
// The queue is bounded by `GRPC_STREAM_QUEUE_BYTES` and refusing a message there is not a bug: a
// handler that never reads must not let one peer's stream grow the process without limit, and the
// refusal is answered as RESOURCE_EXHAUSTED rather than swallowed.
struct GrpcStream::State {
    // One complete message and the bytes it cost on the wire. The wire size travels with the
    // message because the peer is owed exactly that much window back when the handler reads it,
    // and the five byte prefix is part of what it spent.
    struct Queued {
        Buffer message;
        std::size_t wire_bytes = 0;
    };

    std::mutex mutex;
    std::condition_variable ready;
    std::deque<Queued> incoming;
    std::size_t queued_bytes = 0;
    std::string path;
    std::uint32_t stream_id = 0;
    // The shape the route declared, and the two limits it becomes: one request message for a
    // server-streaming method, one answer for a client-streaming one, and zero -- no limit -- for
    // the directions the shape leaves open.
    GrpcMethodKind kind = GrpcMethodKind::Bidi;
    std::size_t request_limit = 0;
    std::size_t answer_limit = 0;
    // Counted under the same lock as the queues they gate, so a caller cannot get past a limit by
    // arriving while the handler is between two reads.
    std::size_t requests_pushed = 0;
    std::size_t answers_sent = 0;
    // Armed before the handler starts, from the caller's `grpc-timeout` or the endpoint's
    // fallback; the sweep reads it off the stream, and the handler reads it off this.
    std::uint64_t deadline_ms = 0;
    // The request headers, captured when the call was admitted: a streaming method is a method
    // like any other, and the layer that dispatches it reads the same credentials its unary
    // sibling does. Kept in the connection's own pair form rather than converted, so a header
    // arrives at that layer exactly as it arrived here.
    std::vector<std::pair<std::string, std::string>> metadata;
    // Queues one framed message on the wire. False when the connection or the stream is gone, so
    // the handler learns its write was refused instead of believing it was sent.
    std::function<bool(std::string payload)> emit;
    // Ends the stream with this error's status. Installed by the connection; the call is already
    // settled by the time an end arrives twice.
    std::function<bool(ErrorCode error)> end;
    // Bytes the handler queued that the peer's window has not let out yet. A bidirectional
    // method writes while it reads, so this is where "the peer is not keeping up" becomes
    // visible to the writer; the connection lowers it as it flushes.
    std::size_t reserved_bytes = 0;
    // Returns window credit to the peer for one consumed message. Installed by the connection;
    // the read side calls it, never the reactor, because consumption is what it accounts for.
    std::function<void(std::size_t bytes)> credit;
    // Set by a handler that handed the stream on: the endpoint no longer ends it on return.
    bool adopted = false;
    bool peer_finished = false;
    bool settled = false;
    ErrorCode failure = ErrorCode::OK;

    // Reactor side: whether the method's shape has room for one more request message. A
    // server-streaming method takes exactly one, and a second is a caller that did not read the
    // proto rather than a handler that is slow.
    bool accepts_another_request() {
        std::lock_guard<std::mutex> lock(mutex);
        return request_limit == 0 || requests_pushed < request_limit;
    }

    // Reactor side: one complete message, in arrival order, with what it cost on the wire.
    bool push(Buffer message, std::size_t wire_bytes = 0) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (settled || failure != ErrorCode::OK) {
                return false;
            }
            if (queued_bytes + message.size() > GRPC_STREAM_QUEUE_BYTES) {
                return false;
            }
            queued_bytes += message.size();
            requests_pushed += 1;
            incoming.push_back(Queued{std::move(message), wire_bytes});
        }
        ready.notify_one();
        return true;
    }

    // Reactor side: the peer sent END_STREAM. The messages already queued stay readable, which is
    // what makes a server-streaming call able to answer after its caller hung up.
    void close_input() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            peer_finished = true;
        }
        ready.notify_all();
    }

    // Reactor side: the stream is over for a reason other than its handler. A parked recv() wakes
    // up with this error instead of waiting for a message that will never come.
    //
    // The first reason is the one the handler sees. Cancelling a call and then erasing its stream
    // are two reasons arriving together, and the erasure is the consequence, not a second verdict:
    // a reset call must report RPC_CANCELLED, not the closed connection the erasure brings with it.
    void abandon(ErrorCode error) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (settled || failure != ErrorCode::OK) {
                return;
            }
            failure = error;
            peer_finished = true;
        }
        ready.notify_all();
    }
};

inline GrpcStream::GrpcStream(std::shared_ptr<State> state) : state_(std::move(state)) {}

inline const std::string& GrpcStream::path() const noexcept {
    return state_->path;
}

inline std::uint32_t GrpcStream::stream_id() const noexcept {
    return state_->stream_id;
}

inline const std::vector<std::pair<std::string, std::string>>& GrpcStream::metadata()
    const noexcept {
    return state_->metadata;
}

inline void GrpcStream::adopt() {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->adopted = true;
}

inline bool GrpcStream::adopted() const noexcept {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->adopted;
}

inline Expected<bool> GrpcStream::recv(Buffer& out) {
    std::size_t wire_bytes = 0;
    std::function<void(std::size_t)> credit;
    {
        std::unique_lock<std::mutex> lock(state_->mutex);
        state_->ready.wait(lock, [this] {
            return !state_->incoming.empty() || state_->peer_finished ||
                   state_->failure != ErrorCode::OK;
        });
        if (state_->incoming.empty()) {
            if (state_->failure != ErrorCode::OK) {
                return state_->failure;
            }
            return false;
        }
        out = std::move(state_->incoming.front().message);
        wire_bytes = state_->incoming.front().wire_bytes;
        state_->incoming.pop_front();
        state_->queued_bytes -= out.size();
        credit = state_->credit;
    }
    // The peer is owed the credit for what the handler read, not for what merely arrived: that
    // is what makes the peer's own window the backpressure a slow handler needs, instead of the
    // queue bound being the normal path that fails the call.
    if (credit != nullptr && wire_bytes > 0) {
        credit(wire_bytes);
    }
    return true;
}

inline Expected<void> GrpcStream::send(BufferView payload) {
    if (payload.size() > GRPC_MESSAGE_LIMIT) {
        return ErrorCode::LIMIT_EXCEEDED;
    }
    const std::string framed = encode_grpc_message(payload);
    std::function<bool(std::string)> emit;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->failure != ErrorCode::OK) {
            return state_->failure;
        }
        if (state_->settled) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        // The shape says how many answers the method has: a client-streaming method answers
        // once, and a second write is a handler that disagrees with its own declaration.
        if (state_->answer_limit != 0 && state_->answers_sent >= state_->answer_limit) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        // A message the peer's window cannot take yet is held until it opens, so a handler that
        // writes faster than the peer reads is refused here rather than allowed to grow.
        if (state_->reserved_bytes + framed.size() > GRPC_STREAM_PENDING_BYTES) {
            return ErrorCode::RESOURCE_EXHAUSTED;
        }
        state_->answers_sent += 1;
        state_->reserved_bytes += framed.size();
        emit = state_->emit;
    }
    if (emit == nullptr || !emit(framed)) {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->answers_sent -= 1;
        state_->reserved_bytes -= framed.size();
        return ErrorCode::CONNECTION_CLOSED;
    }
    return make_ok();
}

inline Expected<void> GrpcStream::finish() {
    return end_with(ErrorCode::OK);
}

inline Expected<void> GrpcStream::fail(ErrorCode error) {
    return end_with(error);
}

inline Expected<void> GrpcStream::end_with(ErrorCode error) {
    std::function<bool(ErrorCode)> end;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->settled) {
            return make_ok();
        }
        state_->settled = true;
        if (error != ErrorCode::OK) {
            state_->failure = error;
        }
        end = state_->end;
    }
    state_->ready.notify_all();
    if (end != nullptr) {
        (void)end(error);
    }
    return make_ok();
}

inline bool GrpcStream::peer_finished() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->peer_finished;
}

inline bool GrpcStream::cancelled() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->failure != ErrorCode::OK;
}

inline std::uint64_t GrpcStream::deadline_ms() const noexcept {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->deadline_ms;
}

inline GrpcMethodKind GrpcStream::kind() const noexcept {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->kind;
}

class Http2Server {
public:
    using Handler = std::function<GrpcReply(const GrpcRequest&)>;

    // Answers a path message by message, for the three streaming shapes gRPC defines.
    //
    // The handler runs on `Options::handler_pool` -- a streaming route without one is answered
    // INTERNAL rather than dropped, because recv() waits and the reactor must not. It is called
    // once per stream, before the first message, and owns the stream for as long as it runs;
    // returning without a verdict ends the stream with OK, exactly as `RpcServer`'s stream
    // handler does.
    using StreamHandler = std::function<void(GrpcStream)>;

    // A streaming route: what answers it, and the shape of the method behind it.
    struct StreamRoute {
        StreamHandler handler;
        GrpcMethodKind kind = GrpcMethodKind::Bidi;
    };

    // The one payload encoding this endpoint speaks, and the name it answers to on the wire.
    //
    // Both fields or neither: a compressor with no name cannot be negotiated, and a name with
    // no compressor is a promise the endpoint cannot keep. `encoding` is what a peer sees in
    // `grpc-encoding`, so it has to be the name the compressor actually implements -- "gzip"
    // for a gzip implementation, never a label chosen for how it looks.
    struct GrpcCompression {
        std::string encoding{};
        std::shared_ptr<const codec::Compressor> compressor{};
    };

    struct Options {
        // Builds the byte stream for an accepted socket; empty means plain TCP. A TLS
        // record layer plugs in here exactly as it does for the HTTP/1 server.
        std::function<std::unique_ptr<Transport>(FdGuard)> transport_factory{};
        // Streams one connection may have open at once; also what SETTINGS advertises.
        std::size_t max_concurrent_streams = HTTP2_MAX_CONCURRENT_STREAMS;
        // A connection that neither sends nor receives for this long is closed. Zero keeps
        // them open until the peer closes them, which is what a test wants and a deployment
        // behind a load balancer with its own idle timeout can afford.
        std::uint32_t idle_timeout_ms = HTTP2_IDLE_TIMEOUT_SECONDS * 1000U;
        // A connection quiet for this long is asked to prove it is still there, with a PING, and
        // closed if the acknowledgement does not come back within keepalive_probe_timeout_ms.
        // Zero -- the default -- leaves the idle sweep as the only answer, which cannot tell a
        // peer that died from one that has nothing to say: a half open socket waits out the whole
        // idle timeout, and a quiet client that is perfectly alive loses its connection to it.
        std::uint32_t keepalive_probe_ms = 0;
        // How long a probe may stay unanswered. Kept below a sane idle timeout so a dead peer is
        // reclaimed by the probe rather than by the sweep it was meant to spare.
        std::uint32_t keepalive_probe_timeout_ms = HTTP2_KEEPALIVE_PROBE_TIMEOUT_MS;
        // Length of one frame budget window (HTTP2_FRAME_BUDGET_WINDOW_MS). A test
        // shortens it to watch a window roll over.
        std::uint32_t frame_budget_window_ms = HTTP2_FRAME_BUDGET_WINDOW_MS;
        // The flow-control windows this endpoint grants its peer: what one stream may have
        // in flight, which SETTINGS advertises as SETTINGS_INITIAL_WINDOW_SIZE, and the
        // window of the connection as a whole, for which SETTINGS has no field. Both are
        // 65535 unless changed here. A test shrinks one of them so a single DATA frame is
        // already past what was granted, whatever a read happens to return at once.
        std::uint32_t initial_stream_window_size =
            ::tinyrpc::http2::internal::DEFAULT_INITIAL_WINDOW_SIZE;
        std::uint32_t connection_window_size =
            ::tinyrpc::http2::internal::DEFAULT_INITIAL_WINDOW_SIZE;
        // The policy one peer's sockets and calls are counted against. Empty means no policy:
        // the same object serves HTTP/1 and the mux, so a peer cannot buy a second share by
        // speaking a different version.
        std::shared_ptr<governance::EdgePolicy> edge_policy{};
        // Where a handler runs. Empty -- the default -- keeps it on the reactor thread, which is
        // fast and allocation free and exactly what the bridge onto an in-process service wants:
        // a handler that cannot block. Set it to a started pool and one blocking call costs a
        // worker instead of every connection on that reactor. A pool that was never started is
        // not a reason to fall back silently; the call is shed and counted, because a
        // configuration mistake that turns back into a blocking reactor is the one thing this
        // knob exists to prevent.
        std::shared_ptr<ThreadPool> handler_pool{};
        // The deadline a call gets when the peer sends no `grpc-timeout`. Zero -- the default --
        // means such a call has none, exactly as before, and nothing is armed for it. A peer that
        // does send `grpc-timeout` always gets its deadline honoured, whatever this says: that
        // header is part of the protocol, not a knob.
        std::uint32_t default_call_deadline_ms = 0;
        // The `[tls]` section this listener serves with. Disabled -- the default -- keeps the
        // plaintext path byte for byte. This is the field to set; `transport_factory` above
        // stays as the advanced seam, and setting both is refused when the server starts.
        tls::Assembly tls{};
        // What compressed payloads this endpoint speaks. Empty -- the default -- is the
        // identity only: a compressed request is refused with UNIMPLEMENTED, and every reply
        // says `grpc-encoding: identity` exactly as it did before this field existed. Setting
        // it lets the endpoint decode request bodies compressed with that encoding, bounded by
        // GRPC_MESSAGE_LIMIT, and compress a reply when the caller listed the encoding in its
        // `grpc-accept-encoding` -- the pair grpcurl and grpc-go negotiate without being told.
        GrpcCompression grpc_compression{};
    };

    explicit Http2Server(Reactor& reactor) : Http2Server(reactor, Options{}) {}

    Http2Server(Reactor& reactor, Options options)
        : driver_holder_(reactor), options_(std::move(options)) {}

    explicit Http2Server(IoDriver& driver) : Http2Server(driver, Options{}) {}

    Http2Server(IoDriver& driver, Options options)
        : driver_holder_(driver), options_(std::move(options)) {}

    ~Http2Server() { stop(); }

    Http2Server(const Http2Server&) = delete;
    Http2Server& operator=(const Http2Server&) = delete;

    // Exact match on the raw `:path`, which for a gRPC method is `/package.Service/Method`.
    void route(std::string path, Handler handler) {
        routes_.insert_or_assign(std::move(path), std::move(handler));
    }

    // A route the endpoint answers as soon as the request message is complete, without waiting for
    // the peer to half-close.
    //
    // Pinned by a real client rather than by taste: grpcurl and grpc-go hold a reflective stream
    // open -- they send one `ServerReflectionRequest` and read one answer -- and never send
    // END_STREAM, so a route that answered only on half-close left them waiting until the idle
    // timeout closed the connection, which the client reports as "error reading from server: EOF".
    // The service that answers one message per stream is therefore the one that declares it does
    // not need the stream to end.
    //
    // Everything else is unchanged: the message still has to be exactly one, a second message is
    // still refused, and a route that is not registered here keeps the unary rule -- answer after
    // the peer says the request is over, because a call whose body is still arriving has not been
    // read yet.
    void route_after_first_message(std::string path, Handler handler) {
        answer_on_message_.insert(path);
        route(std::move(path), std::move(handler));
    }

    // Whether `path` is answered on its first complete message. Asked once per DATA frame, so it
    // is a lookup in the same table the route was registered in rather than a second registry.
    bool answers_on_first_message(std::string_view path) const {
        return answer_on_message_.find(std::string(path)) != answer_on_message_.end();
    }

    // One handler for every path under `prefix`, so a gateway that answers every method of a
    // service registers one entry instead of enumerating methods it does not know. The longest
    // matching prefix wins, and an exact route always beats a prefix, which is what lets
    // `/healthz` stay a plain route next to `/tinyrpc.Echo/`.
    void route_prefix(std::string prefix, Handler handler) {
        for (auto& entry : prefix_routes_) {
            if (entry.first == prefix) {
                entry.second = std::move(handler);
                return;
            }
        }
        prefix_routes_.emplace_back(std::move(prefix), std::move(handler));
    }

    // A route that speaks streams, and the shape of the method behind it. Exact paths only: a
    // streaming method is one name with one shape, and a prefix that answered every method of a
    // service would have to know a shape per method.
    //
    // The shape is declared here because the wire does not carry it -- a caller's frames look the
    // same whatever the method is -- and the endpoint holds each caller to what was declared: a
    // server-streaming method is refused a second request message, a client-streaming one a second
    // answer, a `Unary` path a stream at all. `Bidi`, the default, is the shape that constrains
    // nothing, which is what a route with no declaration has always been served as.
    //
    // Neither this nor `route` is "the unary one": a path registered here is answered by the
    // stream handler even if a unary handler exists for it, and a path with no streaming route
    // takes the unary path unchanged.
    void route_stream(std::string path, StreamHandler handler,
                      GrpcMethodKind kind = GrpcMethodKind::Bidi) {
        stream_routes_.insert_or_assign(std::move(path), StreamRoute{std::move(handler), kind});
    }

    // The services the route table implies: a gRPC path is `/package.Service/Method`, so what
    // sits between the first and the second slash is a service this endpoint answers for. Sorted
    // and deduplicated, because reflection sorts it too and a client comparing two lists should
    // not see the order routes happened to be registered in.
    //
    // A path without that shape -- `/healthz`, a prefix route a gateway installed -- is not
    // reported: reflection that named it would send a client to call something that is not a
    // method of any service. A prefix route's services are the gateway's to register, since this
    // layer never sees them.
    std::vector<std::string> service_names() const {
        std::vector<std::string> names;
        for (const auto& entry : routes_) {
            const std::string& path = entry.first;
            const std::size_t first = path.find('/', 1);
            if (first == std::string::npos || path.front() != '/') {
                continue;
            }
            if (path.find('/', first + 1) != std::string::npos) {
                continue;
            }
            if (first == 1 || first + 1 >= path.size()) {
                continue;
            }
            names.push_back(path.substr(1, first - 1));
        }
        std::sort(names.begin(), names.end());
        names.erase(std::unique(names.begin(), names.end()), names.end());
        return names;
    }

    // Installs the policy that counts connections per peer and calls per connection. A
    // connection keeps the handle it was admitted as, so swapping this while the server runs is
    // safe: the old connections give their quota back to the policy that took it and new ones
    // start against the new one.
    void set_edge_policy(std::shared_ptr<governance::EdgePolicy> policy) noexcept {
        options_.edge_policy = std::move(policy);
    }

    std::shared_ptr<governance::EdgePolicy> edge_policy() const noexcept {
        return options_.edge_policy;
    }

    Expected<void> start(std::string_view ip, std::uint16_t port) {
        open_offload_gate();
        const Expected<void> prepared = prepare();
        if (!prepared) {
            return prepared.error();
        }
        auto listener = listen_tcp(ip, port);
        if (!listener.has_value()) {
            return listener.error();
        }
        const std::uint16_t bound = listener->port();
        acceptor_ = std::make_unique<Acceptor>(driver_holder_.get(), std::move(*listener),
                                               [this] { return accept_pending(); });
        const Expected<void> started = acceptor_->start();
        if (!started.has_value()) {
            acceptor_.reset();
            return started.error();
        }
        port_ = bound;
        TINYRPC_LOG_INFO("http2 server listening on %s:%u", std::string(ip).c_str(), port_);
        return make_ok();
    }

    // The idle clock, also the clock the keepalive probes and the call deadlines ride on. A server
    // with none of the three configured is a configuration, not a missing step, so this succeeds
    // and creates nothing in that case. Idempotent.
    Expected<void> prepare() {
        // Asked once here so a section beside a hand-built factory, or a client-side assembly
        // wired into a listener, is refused before the socket opens rather than on the first
        // connection. The accept path asks again for the reload, not for the validation.
        custom_layer_ = options_.transport_factory
                            ? tls::Custom::from_factory(
                                  std::make_shared<const tls::Factory>(options_.transport_factory))
                            : tls::Custom{};
        const auto wired = resolve_tls(options_.tls, custom_layer_, tls::Endpoint::accept());
        if (!wired) {
            return wired.error();
        }
        // Whether this listener terminates TLS, asked once: `adopt` needs it to tell "the peer
        // negotiated nothing because there was nothing to negotiate" (h2c) from "the peer is an
        // https client that settled on no protocol at all", and those two must not share a verdict.
        tls_listener_ = options_.tls.enabled() || options_.transport_factory != nullptr;
        // A compression pair that cannot be honoured is refused here, before the socket opens,
        // for the same reason the TLS wiring is: discovered at start, it is a configuration
        // error with a message; discovered on the first call, it is a protocol failure that
        // looks like the peer's fault.
        if (!validate_compression()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (clock_ != nullptr ||
            (options_.idle_timeout_ms == 0 && options_.keepalive_probe_ms == 0 &&
             options_.default_call_deadline_ms == 0)) {
            return make_ok();
        }
        return ensure_clock();
    }

    // What this server was configured with. `ProtocolMux` owns the listener and the
    // handshake for both arms, so it is the only place that can see that two of them claim
    // TLS at once -- and until now it held two bare pointers and could see nothing.
    const Options& options() const noexcept { return options_; }

    // Created on demand as well as at start(): a peer's own `grpc-timeout` can ask for the sweep on
    // a server that configured no timers at all, and dispatch() is the reactor thread, which is
    // where the wheel wants its timers built.
    Expected<void> ensure_clock() {
        if (clock_ != nullptr) {
            return make_ok();
        }
        auto clock = std::make_unique<::tinyrpc::net::internal::PeriodicTimer>(
            driver_holder_.get(), TIMER_WHEEL_TICK_MS, [this] { on_tick(); });
        if (!clock->valid()) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        clock_ = std::move(clock);
        return make_ok();
    }

    // Takes a connection another listener accepted and already identified as HTTP/2, with the
    // bytes it read before deciding -- usually the client preface's first four bytes. The
    // transport arrives past any handshake, and the peer may or may not have finished its
    // preface when this returns.
    // Same contract as `HttpServer::adopt`: only an accepted connection takes the transport, so
    // a refusal closes the socket after the caller has rolled back its counters. `edge` is the
    // charge the caller already took for this socket, handed over so the connection releases it
    // when it ends; re-admitting here would charge one socket twice.
    //
    // A transport whose ALPN settled on something other than `h2` is refused before a connection
    // exists, so not even our SETTINGS goes out to a peer that would never parse it.
    //
    // A TLS listener settles on *nothing* when the peer offers no protocol this endpoint speaks --
    // an `http/1.1`-only client lands exactly here, with an empty negotiation rather than a
    // mismatch -- and RFC 9113 section 3.2 puts `h2` in ALPN for `https`, so an empty negotiation
    // from a TLS peer is a refusal too. On a plaintext listener the same empty string means "h2c,
    // prior knowledge", which is why this verdict belongs to the listener and not to the value.
    bool adopt(std::unique_ptr<Transport>& transport, std::string_view preloaded,
               governance::EdgeConnection edge = {}) {
        if (transport == nullptr) {
            return false;
        }
        const std::string_view negotiated = transport->negotiated_protocol();
        // `prepare` first: the verdict below needs to know whether this listener terminates TLS,
        // and that is what `prepare` resolves.
        if (!prepare().has_value()) {
            return false;
        }
        if (!alpn_admits(negotiated)) {
            ::tinyrpc::tls::note_alpn_rejection(metrics_.load(std::memory_order_acquire),
                                                ::tinyrpc::tls::AlpnRole::Server, negotiated);
            return false;
        }
        if (connections_.size() >= SERVER_MAX_CONNECTION_COUNT) {
            return false;
        }
        const std::uint64_t id = next_id_++;
        auto connection =
            std::make_unique<H2Connection>(*this, id, std::move(transport), std::move(edge));
        H2Connection* raw = connection.get();
        const auto added =
            driver_holder_.get().add(raw->fd(), raw, EventMask::READABLE | EventMask::EDGE);
        if (!added.has_value()) {
            TINYRPC_LOG_DEBUG("http2 reactor add failed fd=%d", raw->fd());
            transport = connection->release_transport();
            return false;
        }
        connections_.emplace(id, std::move(connection));
        live_connections_.fetch_add(1, std::memory_order_relaxed);
        // The connection is adopted once it is on the reactor, whatever the preloaded bytes turn
        // out to be: `feed` answers whether the connection is still open, and a peer whose
        // preface was already refused has been answered by this server, not refused by the
        // caller. Reporting that as a refusal would make the mux drop a connection it handed
        // over correctly.
        (void)raw->feed(preloaded);
        // Our SETTINGS were queued by the constructor; a peer that is waiting to read before it
        // writes must not wait for an event that its own silence would postpone.
        (void)raw->flush_pending();
        return true;
    }

    // Reactor thread only, or after the loop has stopped: it unregisters descriptors.
    void stop() {
        close_offload_gate();
        if (acceptor_ != nullptr) {
            acceptor_->close();
            acceptor_.reset();
        }
        if (clock_ != nullptr) {
            clock_.reset();
        }
        for (auto& entry : connections_) {
            (void)driver_holder_.get().remove(entry.second->fd());
            entry.second->close();
        }
        connections_.clear();
        live_connections_.store(0, std::memory_order_relaxed);
        open_streams_.store(0, std::memory_order_relaxed);
        port_ = 0;
    }

    std::uint16_t port() const noexcept { return port_; }

    // The protocol's own goodbye: GOAWAY names the last stream this endpoint will answer, so a
    // peer learns to send no more calls and which of the ones it already sent may be moved
    // elsewhere. The listener goes first, then every connection is told, and the calls still in
    // flight -- the reply held by flow control, the body still arriving -- are allowed to finish
    // before this returns. `grace` bounds the wait, because a peer that stops reading must not
    // hold the process open; when it runs out the streams left open are logged rather than
    // silently dropped.
    //
    // The sockets themselves stay for `stop()`, the same division of labour HttpServer::drain
    // makes: a drain announces and waits, the reactor owner closes. Call it from off the reactor
    // thread, because it sleeps. Idempotent.
    void drain(std::chrono::milliseconds grace) {
        if (shutdown_started_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        draining_.store(true, std::memory_order_release);
        // The announcement belongs to the reactor: it owns the listener's registration and the
        // write buffers, and this thread owns neither.
        driver_holder_.get().post([this] { begin_draining(); });
        const auto deadline = std::chrono::steady_clock::now() + grace;
        while (open_stream_count() > 0 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const std::size_t remaining = open_stream_count();
        if (remaining > 0) {
            TINYRPC_LOG_WARN("http2 drain timed out with %zu stream(s) open", remaining);
        } else {
            TINYRPC_LOG_INFO("http2 server drained on port %u", port_);
        }
    }

    bool draining() const noexcept { return draining_.load(std::memory_order_acquire); }

    // Called on the reactor thread as the drain begins, before the listener is unregistered, so a
    // health table can say NOT_SERVING while the connection that a load balancer is still using
    // is open. The order matters: flipping the answer first is what gives the balancer somewhere
    // else to send the next request, and announcing GOAWAY first would have it retry here.
    void add_drain_observer(std::function<void()> observer) {
        drain_observers_.push_back(std::move(observer));
    }

    // Streams accepted but not finished: a call whose body is still arriving, or whose reply
    // flow control has not let out yet. What drain() waits for.
    // Where a refused connection is counted. Set it before the listener starts; the pointer is
    // read on whichever thread runs the reactor for each admit, so it travels the way
    // `RpcServer::set_metrics` does -- release here, acquire at the read -- rather than as an
    // option copied at construction, because a caller often builds the registry afterwards.
    void set_metrics(metrics::Registry* registry) noexcept {
        metrics_.store(registry, std::memory_order_release);
    }

    std::size_t open_stream_count() const noexcept {
        return open_streams_.load(std::memory_order_acquire);
    }

    std::uint64_t request_count() const noexcept {
        return requests_.load(std::memory_order_relaxed);
    }

    std::uint64_t error_count() const noexcept { return errors_.load(std::memory_order_relaxed); }

    std::size_t connection_count() const noexcept {
        return live_connections_.load(std::memory_order_relaxed);
    }

    // Keepalive probes this endpoint has sent, and how many of them a peer failed to answer.
    // The pair is what tells an operator whether the probe interval is doing anything at all.
    std::uint64_t probes_sent() const noexcept {
        return probes_sent_.load(std::memory_order_relaxed);
    }

    std::uint64_t probe_timeouts() const noexcept {
        return probe_timeouts_.load(std::memory_order_relaxed);
    }

    std::size_t route_count() const noexcept { return routes_.size(); }

    // Calls that ran on the configured pool rather than the reactor thread, replies that came
    // back too late to have anywhere to go, and calls shed because the pool would not take them.
    // Together they say whether the pool is doing the work and whether it is the right size.
    std::uint64_t offloaded_call_count() const noexcept {
        return offloaded_calls_.load(std::memory_order_relaxed);
    }

    std::uint64_t dropped_reply_count() const noexcept {
        return dropped_replies_.load(std::memory_order_relaxed);
    }

    std::uint64_t shed_call_count() const noexcept {
        return shed_calls_.load(std::memory_order_relaxed);
    }

    // Calls this endpoint answered DEADLINE_EXCEEDED because their handler outlived them. A call
    // the peer made with a deadline that it then answered normally does not count: only the one
    // the endpoint took away from its handler does.
    std::uint64_t deadline_exceeded_count() const noexcept {
        return deadline_exceeded_.load(std::memory_order_acquire);
    }

    // The fallback deadline for calls that carry no `grpc-timeout`. Takes effect for calls
    // dispatched after the call to this; a call already running keeps the deadline it was
    // admitted with, which is what makes this a live knob rather than a restart. Reactor thread,
    // or before start(), for the same reason as set_edge_policy: a connection may be reading it.
    void set_default_call_deadline_ms(std::uint32_t value) noexcept {
        options_.default_call_deadline_ms = value;
    }

    // The fallback deadline currently in force, so a caller that moved it can read it back rather
    // than infer it from the next call.
    std::uint32_t default_call_deadline_ms() const noexcept {
        return options_.default_call_deadline_ms;
    }

private:
    // The compression pair is either both empty -- the identity only -- or both set. A name
    // without a compressor is a promise nothing behind it can keep, a compressor without a
    // name cannot be negotiated, and "compress with identity" is a sentence with no meaning;
    // all three are refused at prepare() rather than turned into a per-call surprise.
    bool validate_compression() const {
        const GrpcCompression& compression = options_.grpc_compression;
        if (compression.encoding.empty() && compression.compressor == nullptr) {
            return true;
        }
        if (compression.encoding.empty() || compression.compressor == nullptr) {
            TINYRPC_LOG_ERROR(
                "http2 compression needs both an encoding name and a compressor; got %s",
                compression.encoding.empty() ? "a compressor without a name"
                                             : "a name without a compressor");
            return false;
        }
        if (::tinyrpc::http2::internal::is_identity_encoding(compression.encoding)) {
            TINYRPC_LOG_ERROR("http2 compression cannot be named '%s': that is no compression",
                              compression.encoding.c_str());
            return false;
        }
        if (!::tinyrpc::http2::internal::is_valid_field_value(compression.encoding)) {
            TINYRPC_LOG_ERROR("http2 compression encoding '%s' is not a valid header value",
                              compression.encoding.c_str());
            return false;
        }
        return true;
    }

    // The question a worker asks before it reaches into the server: is this endpoint still here?
    // A handler on a pool can finish after its connection closed, after drain() and after stop(),
    // and the reply then has nowhere to go. The worker posts under this lock, the reactor writes
    // the reply under it, and stop() closes it -- so "the server is gone" is decided in one place
    // rather than inferred from three timestamps that move independently.
    struct OffloadGate {
        std::mutex mutex;
        bool alive = true;
    };

    void close_offload_gate() {
        std::lock_guard<std::mutex> lock(offload_gate_->mutex);
        offload_gate_->alive = false;
    }

    // A stopped server is not a server that refused every call: start() reopens what stop() closed,
    // so a start/stop/start cycle offloads exactly as before.
    void open_offload_gate() {
        std::lock_guard<std::mutex> lock(offload_gate_->mutex);
        offload_gate_->alive = true;
    }

    // The handler for one path: exact first, then the longest prefix, then nothing. Called on
    // the reactor thread, where the route tables are the only writers' neighbour.
    const Handler* resolve(std::string_view path) const {
        const auto exact = routes_.find(std::string(path));
        if (exact != routes_.end()) {
            return &exact->second;
        }
        const Handler* best = nullptr;
        std::size_t best_length = 0;
        for (const auto& entry : prefix_routes_) {
            if (entry.first.size() <= best_length || entry.first.size() > path.size()) {
                continue;
            }
            if (path.compare(0, entry.first.size(), entry.first) != 0) {
                continue;
            }
            best = &entry.second;
            best_length = entry.first.size();
        }
        return best;
    }
    const StreamRoute* resolve_stream(std::string_view path) const {
        const auto exact = stream_routes_.find(std::string(path));
        return exact == stream_routes_.end() ? nullptr : &exact->second;
    }

    static std::uint64_t steady_now_ms() noexcept {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
    }

    // One tick of the idle clock, and of the keepalive probes and call deadlines that ride on it.
    // A sweep rather than
    // a timer per connection: an HTTP/2 connection is long lived and there are few of them, so
    // comparing one timestamp each costs less than the bookkeeping a pending timer per connection
    // would need.
    //
    // The questions are asked in one pass and answered in the order that decides them: a probe
    // that has gone unanswered is a dead peer and goes first, a quiet connection is asked next, a
    // call past its deadline is answered on its own stream, and the idle sweep runs last over
    // whatever the others left. A connection already past its idle timeout is not probed -- the
    // probe would only cost a round trip before the same close -- and one waiting on a probe is
    // left to that probe's deadline rather than swept, so the two verdicts never race for a
    // silence both of them can see.
    void on_tick() {
        const bool probing = options_.keepalive_probe_ms != 0;
        const bool sweeping = options_.idle_timeout_ms != 0;
        const std::uint64_t now = steady_now_ms();
        std::vector<std::uint64_t> dead;
        std::vector<std::uint64_t> to_probe;
        std::vector<std::uint64_t> expired;
        std::vector<std::uint64_t> unflushed;
        std::vector<std::pair<std::uint64_t, std::uint32_t>> overdue;
        for (const auto& entry : connections_) {
            const H2Connection& connection = *entry.second;
            if (connection.closed()) {
                continue;
            }
            // A failed connection is waiting for its GOAWAY to be taken, and nothing else it can
            // be asked applies: it has no streams to answer, and probing or sweeping it by idleness
            // would be a slower way of saying the same thing. The grace is the whole question.
            if (connection.closing_after_flush()) {
                if (now >= connection.closing_deadline_ms()) {
                    unflushed.push_back(entry.first);
                }
                continue;
            }
            if (connection.has_deadlines()) {
                connection.collect_overdue_calls(entry.first, now, overdue);
            }
            if (!sweeping && !probing) {
                continue;
            }
            const std::uint64_t quiet_ms = now - connection.last_activity_ms();
            // The probe's own deadline is the verdict for a connection waiting on one, and it is
            // asked before the sweep: the peer's answer may already be in the socket, unread only
            // because this thread got here late, and closing the connection at the idle deadline
            // would call a peer dead on evidence nobody waited for. The sweep is the fallback for
            // a silence no probe is watching.
            if (probing && connection.probe_in_flight()) {
                if (now - connection.probe_sent_ms() >= options_.keepalive_probe_timeout_ms) {
                    dead.push_back(entry.first);
                }
                continue;
            }
            if (sweeping && quiet_ms >= options_.idle_timeout_ms) {
                expired.push_back(entry.first);
                continue;
            }
            if (!probing) {
                continue;
            }
            if (quiet_ms >= options_.keepalive_probe_ms) {
                to_probe.push_back(entry.first);
            }
        }
        for (const std::uint64_t id : dead) {
            on_probe_timeout(id);
        }
        for (const std::uint64_t id : to_probe) {
            probe(id);
        }
        // Before the idle sweep: a call whose deadline passed is answered while its stream is
        // still open, and a connection the sweep is about to close answers nothing anyway.
        for (const auto& call : overdue) {
            expire_call(call.first, call.second);
        }
        for (const std::uint64_t id : expired) {
            on_idle_timeout(id);
        }
        // Last, because these are already over: a peer that would not read its ending has been
        // given the grace, and the descriptor is worth more to the process than the frame is to
        // that peer.
        for (const std::uint64_t id : unflushed) {
            TINYRPC_LOG_WARN("http2 connection id=%llu closed: the ending was never accepted",
                             static_cast<unsigned long long>(id));
            drop_connection(id);
        }
    }

    // Reactor thread. The listener goes first, so no connection can appear while the ones
    // already here are being told the endpoint is closing. A connection with nothing in flight
    // has nothing to wait for, so a peer that is only holding the socket open is told and left
    // to close it; the descriptor itself goes with stop().
    void begin_draining() {
        for (auto& observer : drain_observers_) {
            observer();
        }
        if (acceptor_ != nullptr) {
            acceptor_->close();
            acceptor_.reset();
        }
        for (auto& entry : connections_) {
            entry.second->announce_goaway(entry.second->last_peer_stream());
        }
    }

    // Takes a connection out of the live set: the map entry goes, the descriptor is unregistered,
    // then the socket closes. Dropped from the map before the socket goes, so a peer that observes
    // EOF does not still see the connection in connection_count().
    void drop_connection(std::uint64_t id) {
        const auto iterator = connections_.find(id);
        if (iterator == connections_.end()) {
            return;
        }
        if (iterator->second->closed()) {
            connections_.erase(iterator);
            live_connections_.fetch_sub(1, std::memory_order_relaxed);
            return;
        }
        auto owned = std::move(iterator->second);
        connections_.erase(iterator);
        live_connections_.fetch_sub(1, std::memory_order_relaxed);
        (void)driver_holder_.get().remove(owned->fd());
        owned->close();
    }

    void on_idle_timeout(std::uint64_t id) {
        const auto iterator = connections_.find(id);
        if (iterator == connections_.end() || iterator->second->closed()) {
            drop_connection(id);
            return;
        }
        TINYRPC_LOG_INFO("http2 connection id=%llu idle timeout after %u ms",
                         static_cast<unsigned long long>(id), options_.idle_timeout_ms);
        drop_connection(id);
    }

    // Sends the probe, or gives up on the connection if the write itself fails: a peer whose socket
    // no longer takes nine bytes is gone for the same reason a silent one is.
    void probe(std::uint64_t id) {
        const auto iterator = connections_.find(id);
        if (iterator == connections_.end()) {
            return;
        }
        H2Connection& connection = *iterator->second;
        if (connection.closed() || connection.probe_in_flight()) {
            return;
        }
        if (!connection.send_probe(steady_now_ms())) {
            TINYRPC_LOG_WARN("http2 connection id=%llu closed: keepalive probe could not be sent",
                             static_cast<unsigned long long>(id));
            drop_connection(id);
            return;
        }
        probes_sent_.fetch_add(1, std::memory_order_relaxed);
        TINYRPC_LOG_DEBUG("http2 connection id=%llu probed after %u ms of quiet",
                          static_cast<unsigned long long>(id), options_.keepalive_probe_ms);
    }

    void on_probe_timeout(std::uint64_t id) {
        const auto iterator = connections_.find(id);
        if (iterator == connections_.end() || iterator->second->closed()) {
            drop_connection(id);
            return;
        }
        probe_timeouts_.fetch_add(1, std::memory_order_relaxed);
        TINYRPC_LOG_WARN("http2 connection id=%llu closed: keepalive probe unanswered after %u ms",
                         static_cast<unsigned long long>(id), options_.keepalive_probe_timeout_ms);
        drop_connection(id);
    }

    // The deadline passed while the handler still ran. The handler is not interrupted -- nothing
    // portable takes a thread off its work -- it is only told, through the context it holds, that
    // its answer is no longer wanted; if it is on the pool it notices the next time it looks and
    // returns, and the answer it then submits is dropped on arrival like any other answer to a
    // stream that has gone. An inline handler is not stopped either: it returns when it returns,
    // and the reply is refused at write time by the same check this one makes.
    //
    // Answering here is what keeps the peer from waiting: DEADLINE_EXCEEDED goes out on the stream
    // now, the stream is erased and its concurrency slot returns to the connection, so a peer that
    // gave up on a call can still use the connection for the next one.
    void expire_call(std::uint64_t connection_id, std::uint32_t stream_id) {
        const auto iterator = connections_.find(connection_id);
        if (iterator == connections_.end() || iterator->second->closed()) {
            return;
        }
        // Booked inside the connection, before the frame is even buffered, so the count cannot be
        // behind an answer the peer has already read. `release` keeps the increment from being
        // reordered past the `flush()` that hands the frame to the socket; the getter pairs with
        // `acquire`.
        const bool expired = iterator->second->expire_call(
            stream_id, [this] { deadline_exceeded_.fetch_add(1, std::memory_order_release); });
        if (!expired) {
            return;
        }
        TINYRPC_LOG_DEBUG("http2 connection id=%llu stream id=%u answered DEADLINE_EXCEEDED",
                          static_cast<unsigned long long>(connection_id),
                          static_cast<unsigned>(stream_id));
    }

    // Reactor thread. A streaming handler read a message, so its peer may send that much more.
    // Nothing is counted when the stream is gone: a reset races consumption the same way it races
    // a write, and a frame about a call that no longer exists is not an answer.
    void on_offloaded_stream_credit(std::uint64_t connection_id, std::uint32_t stream_id,
                                    std::size_t bytes) {
        const auto iterator = connections_.find(connection_id);
        if (iterator == connections_.end() || iterator->second->closed()) {
            return;
        }
        H2Connection& connection = *iterator->second;
        if (!connection.release_stream_credit(stream_id, bytes)) {
            return;
        }
        if (!connection.flush()) {
            connection.close();
            return;
        }
        if (connection.wants_writable()) {
            connection.reactor_modify_write();
        }
    }

    // Reactor thread. One message a streaming handler queued comes back here to be written, and
    // by then the stream may be gone: the peer reset it, or the connection closed while the
    // handler was still reading. The message then has nobody to go to, which is counted rather
    // than written as a frame about a call that no longer exists.
    void on_offloaded_stream_message(std::uint64_t connection_id, std::uint32_t stream_id,
                                     const std::string& payload) {
        const auto iterator = connections_.find(connection_id);
        if (iterator == connections_.end() || iterator->second->closed()) {
            dropped_replies_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        H2Connection& connection = *iterator->second;
        if (!connection.write_stream_message(stream_id, payload)) {
            return;
        }
        if (!connection.flush()) {
            connection.close();
            return;
        }
        if (connection.wants_writable()) {
            connection.reactor_modify_write();
        }
    }

    // Reactor thread. The handler's verdict: the trailers, then whatever flow control still holds
    // back goes out with the next window update like any other answer.
    void on_offloaded_stream_end(std::uint64_t connection_id, std::uint32_t stream_id,
                                 ErrorCode error) {
        const auto iterator = connections_.find(connection_id);
        if (iterator == connections_.end() || iterator->second->closed()) {
            dropped_replies_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        H2Connection& connection = *iterator->second;
        if (!connection.end_stream_call(stream_id, error)) {
            return;
        }
        if (!connection.flush()) {
            connection.close();
            return;
        }
        if (connection.wants_writable()) {
            connection.reactor_modify_write();
        }
    }

    // Reactor thread. A call that ran on the pool comes back here to be written, and by then the
    // stream may be gone: the peer reset it, or the connection closed while the handler was still
    // running. The answer then has nobody to go to, and saying so out loud is better than writing
    // a frame about a call that no longer exists.
    void on_offloaded_reply(std::uint64_t connection_id, std::uint32_t stream_id,
                            const GrpcReply& reply, bool threw) {
        if (threw) {
            errors_.fetch_add(1, std::memory_order_relaxed);
        }
        const auto connection = connections_.find(connection_id);
        if (connection == connections_.end() || connection->second->closed()) {
            dropped_replies_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        connection->second->deliver_reply(stream_id, reply);
    }

    // Per-stream state. A unary call needs little: what the request named, the body as it
    // arrives, and whatever part of the reply the peer's window has not let out yet.
    struct Stream {
        std::string path;
        std::string body;
        std::string pending;
        // The request's regular fields, which the handler sees as gRPC metadata: an
        // `authorization` bearer token arrives this way, and so does a trace header.
        std::vector<std::pair<std::string, std::string>> metadata;
        std::vector<std::pair<std::string, std::string>> trailers;
        std::int64_t send_window = ::tinyrpc::http2::internal::DEFAULT_INITIAL_WINDOW_SIZE;
        std::int64_t recv_window = ::tinyrpc::http2::internal::DEFAULT_INITIAL_WINDOW_SIZE;
        std::uint32_t pending_recv_credit = 0;
        bool headers_done = false;
        bool remote_closed = false;
        bool trailers_sent = false;
        // The handler has been started for this stream. A route that answers on its first message
        // and a peer that also half-closes would otherwise reach `dispatch` twice, and the second
        // call would run the handler again only to have its answer dropped.
        bool dispatched = false;
        // The declared message size has been read from the prefix and judged once. A flag
        // rather than a recomputation per frame: the prefix does not change.
        bool size_checked = false;
        // Steady clock instant this call's deadline lands on, 0 when it has none. Zero is the
        // whole off switch: nothing is armed, nothing is swept, and the handler gets no context.
        std::uint64_t deadline_ms = 0;
        // Handed to the handler and shared with this stream, because the answer can outlive the
        // stream: a pooled handler still holds it after the reactor has erased the stream it came
        // from, and a raw pointer into this struct would dangle the moment that happened.
        std::shared_ptr<CallContext> context;
        // Set when a streaming route owns this stream. The state is shared with the handler, so a
        // handler still parked in recv() when the stream is erased is woken by `abandon` rather
        // than left holding a pointer into this map.
        std::shared_ptr<GrpcStream::State> call;
        // Whether the response HEADERS have gone out. A streaming answer sends them with its first
        // message or with its trailers, whichever comes first.
        bool headers_sent = false;
    };

    class H2Connection : public EventHandler {
    public:
        H2Connection(Http2Server& server, std::uint64_t id, std::unique_ptr<Transport> transport,
                     governance::EdgeConnection edge)
            : server_(server),
              id_(id),
              transport_(std::move(transport)),
              edge_(std::move(edge)),
              connection_recv_window_(
                  static_cast<std::int64_t>(server.options_.connection_window_size)) {
            TINYRPC_LOG_DEBUG("http2 connection id=%llu accepted",
                              static_cast<unsigned long long>(id_));
            // Sent before the preface arrives: a server may, and it saves a round trip.
            outgoing_ = ::tinyrpc::http2::internal::make_server_settings_frame(
                server_.options_.initial_stream_window_size);
            last_activity_ms_ = steady_now_ms();
        }

        std::uint64_t last_activity_ms() const noexcept { return last_activity_ms_; }

        // The highest stream this peer opened and this endpoint accepted: what GOAWAY promises
        // to answer, and the line above which a later stream is refused.
        std::uint32_t last_peer_stream() const noexcept { return last_peer_stream_; }

        NativeSocket fd() const override {
            return transport_ != nullptr ? transport_->fd() : INVALID_NATIVE_SOCKET;
        }

        // Hands the transport back so a caller that refused the connection can undo its own
        // bookkeeping before anything observes the close.
        std::unique_ptr<Transport> release_transport() noexcept { return std::move(transport_); }

        void close() noexcept {
            if (closed_) {
                return;
            }
            // Streams die with the connection, and the count drain() waits on must not leak
            // when they do. A handler still running for one of them is told so here: the answer it
            // is about to produce has nobody to go to, and a handler that can see that can stop
            // early instead of finishing work nobody reads.
            if (!streams_.empty()) {
                for (auto& entry : streams_) {
                    if (entry.second.context != nullptr) {
                        entry.second.context->cancel();
                    }
                    if (entry.second.call != nullptr) {
                        entry.second.call->abandon(ErrorCode::CONNECTION_CLOSED);
                    }
                }
                server_.open_streams_.fetch_sub(streams_.size(), std::memory_order_acq_rel);
                streams_.clear();
            }
            armed_deadlines_ = 0;
            // The quota comes back before the descriptor goes: a peer that has spent its share
            // on connections nobody can point at any more is a peer locked out for good.
            edge_.release();
            if (transport_ != nullptr && is_valid_native_socket(transport_->fd())) {
                (void)server_.driver_holder_.get().remove(transport_->fd());
            }
            transport_.reset();
            closed_ = true;
        }

        bool closed() const noexcept { return closed_; }

        // Reactor thread only. The pool's reply path arrives here: the server looks the connection
        // up by id and hands the answer over, and this decides whether the stream it was started
        // for is still there to be answered. A read batch flushes its own frames once it is done,
        // and this is not inside one -- a posted task runs between batches -- so the answer is
        // pushed out here instead of waiting for the next frame the peer happens to send.
        void deliver_reply(std::uint32_t stream_id, const GrpcReply& reply) {
            write_reply(stream_id, reply);
            if (closed_ || outgoing_.empty()) {
                return;
            }
            if (!flush()) {
                close();
                return;
            }
            if (wants_writable()) {
                reactor_modify_write();
            }
        }

        // True while this endpoint waits for the acknowledgement of a keepalive probe. One at a
        // time is enough: a second probe is only worth sending once the first has been answered or
        // given up on, and the payload then identifies the answer without a sequence number.
        bool probe_in_flight() const noexcept { return probe_in_flight_; }

        std::uint64_t probe_sent_ms() const noexcept { return probe_sent_ms_; }

        // Queues one PING carrying this connection's id and reports whether the bytes were taken.
        // A peer whose socket accepts nothing is gone for the same reason a silent one is, so the
        // caller treats a false here as the end of the connection.
        bool send_probe(std::uint64_t now_ms) {
            std::array<std::uint8_t, 8> payload{};
            std::memcpy(payload.data(), &id_, payload.size());
            outgoing_ += ::tinyrpc::http2::internal::make_ping(false, payload);
            probe_in_flight_ = true;
            probe_sent_ms_ = now_ms;
            if (!flush()) {
                return false;
            }
            if (wants_writable()) {
                reactor_modify_write();
            }
            return true;
        }

        // The peer answered a PING. Only the one this endpoint sent counts, and only while it is
        // outstanding: an acknowledgement of a probe already given up on must not resurrect a
        // connection, and a peer's own round trip is not evidence about this one.
        void on_ping_ack(BufferView payload) {
            if (!probe_in_flight_ || payload.size() != 8) {
                return;
            }
            std::array<std::uint8_t, 8> expected{};
            std::memcpy(expected.data(), &id_, expected.size());
            if (std::memcmp(payload.data(), expected.data(), expected.size()) != 0) {
                return;
            }
            probe_in_flight_ = false;
            // A probe answered is the peer saying it is still there, so the idle sweep starts from
            // this moment. That is what makes the probe a keepalive rather than a warning: a quiet
            // client that answers keeps its connection, a dead one loses it to the probe timeout.
            last_activity_ms_ = steady_now_ms();
        }

        // True when nothing is outstanding: the preface matched whole, no partial frame left in the
        // buffer, and no stream still waiting on the peer. Only there may the read budget start a
        // new window, because only there is the peer's next byte the start of something rather than
        // the continuation of something it is sending too slowly.
        bool between_transfers() const {
            return incoming_.empty() &&
                   preface_matched_ >= ::tinyrpc::http2::internal::CLIENT_PREFACE.size() &&
                   streams_.empty();
        }

        bool handle_read() override {
            if (transport_ == nullptr) {
                return false;
            }
            // A connection that has failed is finishing its ending, not serving: its frames are
            // refused by the GOAWAY it owes the peer and its streams are gone, so reading on would
            // only delay the close and refresh a clock the sweep uses to reclaim it. The read
            // interest goes with the frames: nobody is going to look at what the peer still sends.
            if (closing_after_flush_) {
                return reactor_modify_write_only();
            }
            // A peer that owes this endpoint nothing is where one transfer ends and the next
            // begins, so the read budget starts a fresh window there and nowhere else. The idle
            // sweep cannot cover the rest -- every frame a peer dribbles refreshes
            // last_activity_ms_ -- and the window must not restart per read either: a peer sending
            // three bytes of a preface, or one CONTINUATION of a header block, empties the buffer
            // between bytes and would never be measured.
            const bool fresh_transfer = between_transfers();
            std::uint8_t chunk[4096];
            std::size_t received_total = 0;
            for (;;) {
                const IoResult received = server_.driver_holder_.get().read(
                    *transport_, MutableBufferView(chunk, sizeof(chunk)));
                if (received.ok() && received.bytes > 0) {
                    received_total += static_cast<std::size_t>(received.bytes);
                    last_activity_ms_ = steady_now_ms();
                    incoming_.append(chunk, static_cast<std::size_t>(received.bytes));
                    continue;
                }
                if (received.peer_closed()) {
                    close();
                    return false;
                }
                if (received.interrupted()) {
                    continue;
                }
                if (received.would_block()) {
                    break;
                }
                close();
                return false;
            }
            // The record layer settles ALPN as it finishes its handshake, which happens inside the
            // read above -- so this is the first moment the question can be answered, and the last
            // one before a frame is parsed. A peer that negotiated something this endpoint does not
            // speak, or over TLS nothing at all, is dropped here with our SETTINGS still queued:
            // nothing this endpoint sends could be read by it, and a listener that answered anyway
            // would be speaking h2 to a peer that never agreed to it. `plaintext_ready` is the
            // gate: until the handshake is done the answer is not yet "nothing", it is "not yet".
            if (!alpn_checked_ && transport_->plaintext_ready()) {
                alpn_checked_ = true;
                const std::string_view negotiated = transport_->negotiated_protocol();
                if (!server_.alpn_admits(negotiated)) {
                    ::tinyrpc::tls::note_alpn_rejection(
                        server_.metrics_.load(std::memory_order_acquire),
                        ::tinyrpc::tls::AlpnRole::Server, negotiated);
                    close();
                    return false;
                }
            }
            if (received_total != 0) {
                const std::uint64_t now = governance::edge_now_ms();
                if (fresh_transfer) {
                    edge_.restart_read_window(now);
                }
                if (edge_.observe_read(received_total, now)) {
                    // Closed the way the idle sweep closes this peer: nothing complete arrived, so
                    // no call is left owed an answer, and a GOAWAY would be announcing an endpoint
                    // to a peer that has not managed to say what it wanted.
                    TINYRPC_LOG_WARN("http2 connection id=%llu closed: edge policy read budget",
                                     static_cast<unsigned long long>(id_));
                    close();
                    return false;
                }
            }
            if (!process_frames()) {
                return false;
            }
            return_receive_credit();
            if (!flush()) {
                close();
                return false;
            }
            if (wants_writable()) {
                reactor_modify_write();
            }
            return true;
        }

        bool handle_write() override {
            if (!flush()) {
                close();
                return false;
            }
            if (wants_writable()) {
                return true;
            }
            // The ending has been handed to the kernel, which is all a failed connection was
            // waiting for. `send` returning the bytes is not the peer reading them, but the
            // descriptor going now cannot lose them: what is left is TCP's job.
            if (closing_after_flush_) {
                close();
                return false;
            }
            reactor_modify_read();
            return true;
        }

        void handle_error() override { close(); }

        // Bytes that arrived before this connection existed, from a listener that read them to
        // learn which protocol the peer speaks. They are the preface's beginning, so they take
        // exactly the path a socket read would: matched, consumed, then frames.
        bool feed(std::string_view bytes) {
            if (closed_) {
                return false;
            }
            if (!bytes.empty()) {
                incoming_.append(bytes.data(), bytes.size());
            }
            if (!process_frames()) {
                return false;
            }
            return_receive_credit();
            if (!flush()) {
                close();
                return false;
            }
            if (wants_writable()) {
                reactor_modify_write();
            }
            return true;
        }

        // Writes what the constructor queued -- our SETTINGS -- without waiting for the peer
        // to speak first, so a client that reads before it writes is not left waiting.
        bool flush_pending() {
            if (!flush()) {
                close();
                return false;
            }
            if (wants_writable()) {
                reactor_modify_write();
            }
            return true;
        }

        // Queues GOAWAY and remembers the id it promised, so a stream above it is refused rather
        // than half served. Reactor thread: only it owns the write buffer.
        void announce_goaway(std::uint32_t last_stream_id) {
            if (closed_) {
                return;
            }
            goaway_last_stream_ = last_stream_id;
            outgoing_ += ::tinyrpc::http2::internal::make_goaway(
                last_stream_id, ::tinyrpc::http2::internal::FrameError::NoError,
                "server shutting down");
            (void)flush();
            if (wants_writable()) {
                reactor_modify_write();
            }
        }

    private:
        bool flush() {
            if (transport_ == nullptr) {
                return false;
            }
            // Nothing this endpoint says may precede the record layer knowing what was negotiated.
            // A TLS handshake finishes on the peer's bytes -- those arrive as reads, and the read
            // batch flushes what they unblock -- so a queued SETTINGS waits for that batch. Writing
            // earlier would let the first write *drive* the handshake to completion and then hand
            // our SETTINGS to a peer whose ALPN was never looked at, which is the one ordering the
            // check in `handle_read` exists to prevent.
            if (!transport_->plaintext_ready()) {
                return true;
            }
            while (out_offset_ < outgoing_.size()) {
                const IoResult sent = server_.driver_holder_.get().write(
                    *transport_,
                    BufferView(outgoing_.data() + out_offset_, outgoing_.size() - out_offset_));
                if (sent.ok() && sent.bytes > 0) {
                    last_activity_ms_ = steady_now_ms();
                    out_offset_ += static_cast<std::size_t>(sent.bytes);
                    continue;
                }
                if (sent.interrupted()) {
                    continue;
                }
                if ((sent.ok() && sent.bytes == 0) || sent.would_block()) {
                    break;
                }
                return false;
            }
            if (out_offset_ == outgoing_.size()) {
                outgoing_.clear();
                out_offset_ = 0;
            } else if (out_offset_ > 64U * 1024U) {
                // Keep the backlog from growing without bound on a peer that reads slowly.
                outgoing_.erase(0, out_offset_);
                out_offset_ = 0;
            }
            return true;
        }

        // Whether a leftover backlog is worth asking the reactor to watch for writability: a
        // record layer still shaking hands can take nothing, and watching the socket for it would
        // put the handshake behind an event only the peer's bytes can bring.
        bool wants_writable() const noexcept {
            return transport_ != nullptr && transport_->plaintext_ready() &&
                   out_offset_ < outgoing_.size();
        }

        // Waiting on writability alone stops the read side, and a record layer's handshake needs
        // the peer's bytes to make progress: a connection whose first frame was queued before the
        // handshake finished was left waiting for an event that could never arrive. Keeping the
        // read side armed also lets a flow-controlled peer send the window updates that unblock
        // the write it is waiting for.
        void reactor_modify_write() {
            if (!server_.driver_holder_.get()
                     .modify(fd(), EventMask::READABLE | EventMask::WRITABLE)
                     .has_value()) {
                close();
            }
        }

        void reactor_modify_read() {
            if (!server_.driver_holder_.get()
                     .modify(fd(), EventMask::READABLE | EventMask::EDGE)
                     .has_value()) {
                close();
            }
        }

        // Write interest alone, for a connection whose reading is over. Keeping the read side
        // armed is right while the peer still owes frames (a TLS handshake, a window update that
        // unblocks the write), but a failed connection expects nothing more from it: a readable
        // socket that nobody reads wakes the reactor on every turn, which would turn the grace
        // below into a spin. Returns false when the registration could not be changed; the caller
        // then drops the connection, because a connection no reactor watches cannot finish.
        bool reactor_modify_write_only() {
            if (!server_.driver_holder_.get().modify(fd(), EventMask::WRITABLE).has_value()) {
                close();
                return false;
            }
            return true;
        }

        // GOAWAY then close: the peer learns why instead of seeing a bare EOF.
        //
        // The close waits for the frame to leave. A connection that has failed writes its ending
        // into a socket whose buffer may already be full -- during a frame-budget burst the
        // acknowledgements queued ahead of the GOAWAY are what filled it -- so `flush` can come
        // back with bytes still queued, and closing then is how the peer gets a bare EOF and no
        // reason. Staying registered on the write side costs one descriptor until the backlog
        // drains or the grace below expires, and it is the difference between a peer that reads
        // "enhance your calm" and one that cannot tell a refusal from a network fault.
        bool fail_connection(::tinyrpc::http2::internal::FrameError error, std::string_view debug) {
            server_.errors_.fetch_add(1, std::memory_order_relaxed);
            outgoing_ += ::tinyrpc::http2::internal::make_goaway(last_peer_stream_, error, debug);
            if (!flush()) {
                close();
                return false;
            }
            if (out_offset_ < outgoing_.size()) {
                closing_after_flush_ = true;
                closing_deadline_ms_ = steady_now_ms() + HTTP2_GOAWAY_FLUSH_GRACE_MS;
                TINYRPC_LOG_DEBUG("http2 connection id=%llu closing after the GOAWAY is written",
                                  static_cast<unsigned long long>(id_));
                return reactor_modify_write_only();
            }
            close();
            return false;
        }

        // True from a failed connection's last frame until its socket goes: the connection is
        // still registered, but it serves nothing and reads nothing more.
        bool closing_after_flush() const noexcept { return closing_after_flush_; }

        // When the grace for that drain runs out, so the sweep can reclaim a peer that never reads.
        std::uint64_t closing_deadline_ms() const noexcept { return closing_deadline_ms_; }

        // The one place a stream leaves the map, so the server's open-stream count -- what
        // drain() waits on -- cannot drift from it however the stream ended.
        void erase_stream(std::uint32_t stream_id) {
            const auto found = streams_.find(stream_id);
            if (found == streams_.end()) {
                return;
            }
            if (found->second.call != nullptr) {
                // Idempotent: a call that already ended through its handler is settled and this
                // changes nothing, while one whose handler is still parked is woken instead of
                // waiting for a stream that is about to be gone.
                found->second.call->abandon(ErrorCode::CONNECTION_CLOSED);
            }
            if (found->second.deadline_ms != 0) {
                --armed_deadlines_;
            }
            streams_.erase(found);
            server_.open_streams_.fetch_sub(1, std::memory_order_acq_rel);
        }

        // Whether any stream of this connection is waiting on a deadline, so the sweep can skip the
        // per-connection walk on a connection that has none.
        bool has_deadlines() const noexcept { return armed_deadlines_ != 0; }

        // Appends every stream whose deadline has passed. The pair carries the connection id so the
        // caller can answer through the server, which is where the counter lives.
        void collect_overdue_calls(
            std::uint64_t connection_id, std::uint64_t now,
            std::vector<std::pair<std::uint64_t, std::uint32_t>>& out) const {
            for (const auto& entry : streams_) {
                if (entry.second.deadline_ms != 0 && now >= entry.second.deadline_ms) {
                    out.emplace_back(connection_id, entry.first);
                }
            }
        }

        // Answers DEADLINE_EXCEEDED for one stream and forgets it, slot included. False when the
        // stream is already gone, which is the ordinary race with a reply that arrived first.
        //
        // `on_expired` runs before the frame is buffered, let alone flushed. The count it books has
        // to be visible to anyone who can already see this answer on the wire, and the answer
        // reaches the peer the moment `flush()` returns: booking it afterwards left a window,
        // narrow on a fast host and wide on a sanitizer build, in which the peer had read
        // DEADLINE_EXCEEDED while the counter still read zero.
        //
        // The answer is flushed here rather than left in the buffer: this runs from the tick, which
        // is not inside a read batch, so nothing else would push the frame out until the peer
        // happened to send something.
        template <typename OnExpired>
        bool expire_call(std::uint32_t stream_id, OnExpired&& on_expired) {
            const auto found = streams_.find(stream_id);
            if (found == streams_.end()) {
                return false;
            }
            if (found->second.context != nullptr) {
                found->second.context->cancel();
            }
            // A streaming handler is parked in recv(), not watching a context: DEADLINE_EXCEEDED
            // is what wakes it, and it has to be the reason it reports before the stream is erased.
            if (found->second.call != nullptr) {
                found->second.call->abandon(ErrorCode::DEADLINE_EXCEEDED);
            }
            on_expired();
            write_trailers_only(stream_id, GrpcStatus::DeadlineExceeded,
                                "the call deadline expired");
            if (!outgoing_.empty() && !flush()) {
                close();
            }
            return true;
        }

        bool process_frames() {
            for (;;) {
                if (!preface_done_) {
                    const std::size_t needed =
                        ::tinyrpc::http2::internal::CLIENT_PREFACE.size() - preface_matched_;
                    const BufferView pending = incoming_.view();
                    const std::size_t take = std::min(pending.size(), needed);
                    if (take > 0) {
                        if (std::memcmp(pending.data(),
                                        ::tinyrpc::http2::internal::CLIENT_PREFACE.data() +
                                            preface_matched_,
                                        take) != 0) {
                            return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                                   "bad client preface");
                        }
                        preface_matched_ += take;
                        incoming_.consume(take);
                    }
                    if (preface_matched_ < ::tinyrpc::http2::internal::CLIENT_PREFACE.size()) {
                        return true;
                    }
                    preface_done_ = true;
                    continue;
                }
                const BufferView pending = incoming_.view();
                if (pending.size() < ::tinyrpc::http2::internal::FRAME_HEADER_SIZE) {
                    return true;
                }
                const auto parsed = ::tinyrpc::http2::internal::parse_frame_header(pending);
                if (!parsed.has_value()) {
                    return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                           "unreadable frame header");
                }
                const ::tinyrpc::http2::internal::FrameHeader frame = parsed.value();
                if (frame.length > ::tinyrpc::http2::internal::DEFAULT_MAX_FRAME_SIZE) {
                    return fail_connection(::tinyrpc::http2::internal::FrameError::FrameSize,
                                           "frame larger than SETTINGS allows");
                }
                if (pending.size() < ::tinyrpc::http2::internal::FRAME_HEADER_SIZE + frame.length) {
                    return true;
                }
                const BufferView payload =
                    pending.subview(::tinyrpc::http2::internal::FRAME_HEADER_SIZE, frame.length);
                // Handle before consuming: the payload is a view into the buffer, and
                // consume() reclaims the storage when the frame is the whole of it.
                const bool keep = handle_frame(frame, payload);
                incoming_.consume(::tinyrpc::http2::internal::FRAME_HEADER_SIZE + frame.length);
                if (!keep) {
                    return false;
                }
            }
        }

        // RFC 9113 section 10.5: the frames that cost more to answer than to send are
        // counted per window, and a spent budget closes the connection with
        // ENHANCE_YOUR_CALM instead of another answer. Acknowledgements are exempt, since
        // they answer frames this endpoint sent. Returns whether the frame may be processed.
        bool charge_frame_budget(const ::tinyrpc::http2::internal::FrameHeader& frame) {
            const std::uint64_t now = steady_now_ms();
            if (now - budget_window_start_ms_ >= server_.options_.frame_budget_window_ms) {
                budget_window_start_ms_ = now;
                pings_in_window_ = 0;
                settings_in_window_ = 0;
                empty_frames_in_window_ = 0;
                continuations_in_window_ = 0;
                priority_in_window_ = 0;
            }
            std::uint32_t* counter = nullptr;
            std::uint32_t limit = 0;
            const char* reason = nullptr;
            switch (frame.type) {
                case ::tinyrpc::http2::internal::FrameType::Ping:
                    if (!::tinyrpc::http2::internal::has_flag(
                            frame, ::tinyrpc::http2::internal::FLAG_ACK)) {
                        counter = &pings_in_window_;
                        limit = HTTP2_MAX_PINGS_PER_WINDOW;
                        reason = "PING budget spent";
                    }
                    break;
                case ::tinyrpc::http2::internal::FrameType::Settings:
                    if (!::tinyrpc::http2::internal::has_flag(
                            frame, ::tinyrpc::http2::internal::FLAG_ACK)) {
                        counter = &settings_in_window_;
                        limit = HTTP2_MAX_SETTINGS_PER_WINDOW;
                        reason = "SETTINGS budget spent";
                    }
                    break;
                case ::tinyrpc::http2::internal::FrameType::Continuation:
                    counter = &continuations_in_window_;
                    limit = HTTP2_MAX_CONTINUATIONS_PER_WINDOW;
                    reason = "CONTINUATION budget spent";
                    break;
                case ::tinyrpc::http2::internal::FrameType::Priority:
                    counter = &priority_in_window_;
                    limit = HTTP2_MAX_PRIORITY_PER_WINDOW;
                    reason = "PRIORITY budget spent";
                    break;
                default:
                    if (frame.length == 0) {
                        counter = &empty_frames_in_window_;
                        limit = HTTP2_MAX_EMPTY_FRAMES_PER_WINDOW;
                        reason = "empty frame budget spent";
                    }
                    break;
            }
            if (counter == nullptr) {
                return true;
            }
            ++*counter;
            if (*counter <= limit) {
                return true;
            }
            TINYRPC_LOG_WARN("http2 %s: closing the connection", reason);
            return fail_connection(::tinyrpc::http2::internal::FrameError::EnhanceYourCalm, reason);
        }

        bool handle_frame(const ::tinyrpc::http2::internal::FrameHeader& frame,
                          BufferView payload) {
            if (!charge_frame_budget(frame)) {
                return false;
            }
            switch (frame.type) {
                case ::tinyrpc::http2::internal::FrameType::Data:
                    return handle_data(frame, payload);
                case ::tinyrpc::http2::internal::FrameType::Headers:
                    return handle_headers(frame, payload);
                case ::tinyrpc::http2::internal::FrameType::Continuation:
                    return handle_continuation(frame, payload);
                case ::tinyrpc::http2::internal::FrameType::Settings:
                    return handle_settings(frame, payload);
                case ::tinyrpc::http2::internal::FrameType::Ping:
                    return handle_ping(frame, payload);
                case ::tinyrpc::http2::internal::FrameType::WindowUpdate:
                    return handle_window_update(frame, payload);
                case ::tinyrpc::http2::internal::FrameType::RstStream:
                    return handle_rst_stream(frame, payload);
                case ::tinyrpc::http2::internal::FrameType::GoAway:
                    // The peer is leaving; nothing this connection sends can be wanted.
                    close();
                    return false;
                case ::tinyrpc::http2::internal::FrameType::PushPromise:
                    // Only clients receive pushes. A client that sends one is confused
                    // about which end of the connection it is.
                    return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                           "PUSH_PROMISE from a client");
                case ::tinyrpc::http2::internal::FrameType::Priority:
                    return handle_priority(frame, payload);
            }
            // A type this endpoint does not implement is ignored, as the protocol asks.
            return true;
        }

        bool handle_settings(const ::tinyrpc::http2::internal::FrameHeader& frame,
                             BufferView payload) {
            if (frame.stream_id != 0) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                       "SETTINGS on a stream");
            }
            if (::tinyrpc::http2::internal::has_flag(frame, ::tinyrpc::http2::internal::FLAG_ACK)) {
                if (!payload.empty()) {
                    return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                           "SETTINGS ack with a payload");
                }
                return true;
            }
            const std::uint32_t previous = peer_.initial_window_size;
            const auto applied = ::tinyrpc::http2::internal::apply_settings(payload, peer_);
            if (!applied.has_value()) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                       "invalid SETTINGS");
            }
            if (peer_.initial_window_size != previous) {
                // RFC 9113 section 6.9.2: the change applies to every open stream. A
                // decreased initial window may leave a stream window negative, but a
                // window pushed above 2^31-1 is a connection flow-control error.
                const auto delta = static_cast<std::int64_t>(peer_.initial_window_size) -
                                   static_cast<std::int64_t>(previous);
                for (auto& entry : streams_) {
                    if (!::tinyrpc::http2::internal::add_window(entry.second.send_window, delta)) {
                        return fail_connection(::tinyrpc::http2::internal::FrameError::FlowControl,
                                               "SETTINGS initial window exceeds the maximum");
                    }
                }
            }
            // The peer's HEADER_TABLE_SIZE bounds the encoder, and this encoder keeps no
            // dynamic table, so there is nothing to apply. What bounds the decoder is the
            // value this endpoint advertised, and a size update inside a header block can
            // only go down from there.
            outgoing_ += ::tinyrpc::http2::internal::make_settings_ack();
            return true;
        }

        bool handle_ping(const ::tinyrpc::http2::internal::FrameHeader& frame, BufferView payload) {
            if (frame.stream_id != 0) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                       "PING on a stream");
            }
            if (payload.size() != 8) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::FrameSize,
                                       "PING without eight bytes");
            }
            if (::tinyrpc::http2::internal::has_flag(frame, ::tinyrpc::http2::internal::FLAG_ACK)) {
                // The answer to a probe, if this endpoint is waiting for one. Acknowledgements that
                // are not ours cost nothing here and are exempt from the frame budget above.
                on_ping_ack(payload);
                return true;
            }
            std::array<std::uint8_t, 8> echoed{};
            std::memcpy(echoed.data(), payload.data(), echoed.size());
            outgoing_ += ::tinyrpc::http2::internal::make_ping(true, echoed);
            return true;
        }

        // RFC 9113 section 6.3: the frame is deprecated but still legal in any stream state,
        // including idle and closed, so there is no stream to look up. What the protocol
        // insists on is the shape: on a stream, never between the frames of one header block,
        // five bytes long, and never making the stream depend on itself. Everything else
        // about it is advice this endpoint does not act on.
        bool handle_priority(const ::tinyrpc::http2::internal::FrameHeader& frame,
                             BufferView payload) {
            if (frame.stream_id == 0) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                       "PRIORITY on stream 0");
            }
            if (header_block_open_) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                       "PRIORITY inside a header block");
            }
            // A stream error, not a connection error: the frame describes one stream and
            // nothing it says about it changes the rest of the connection.
            const auto fields = ::tinyrpc::http2::internal::parse_priority_fields(payload);
            if (payload.size() != 5 || !fields.has_value()) {
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                outgoing_ += ::tinyrpc::http2::internal::make_rst_stream(
                    frame.stream_id, ::tinyrpc::http2::internal::FrameError::FrameSize);
                erase_stream(frame.stream_id);
                return true;
            }
            if (fields.value().stream_dependency == frame.stream_id) {
                // Section 5.3.1: a stream cannot depend on itself.
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                outgoing_ += ::tinyrpc::http2::internal::make_rst_stream(
                    frame.stream_id, ::tinyrpc::http2::internal::FrameError::Protocol);
                erase_stream(frame.stream_id);
                return true;
            }
            return true;
        }

        bool handle_window_update(const ::tinyrpc::http2::internal::FrameHeader& frame,
                                  BufferView payload) {
            const auto increment = ::tinyrpc::http2::internal::parse_window_update(payload);
            if (!increment.has_value()) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                       "invalid WINDOW_UPDATE");
            }
            const std::int64_t delta = increment.value();
            if (frame.stream_id == 0) {
                if (!::tinyrpc::http2::internal::add_window(connection_window_, delta)) {
                    return fail_connection(::tinyrpc::http2::internal::FrameError::FlowControl,
                                           "connection window exceeds the maximum");
                }
                // Collect first: a stream that finishes here is erased, and erasing while
                // iterating the map would invalidate the loop.
                std::vector<std::uint32_t> waiting;
                waiting.reserve(streams_.size());
                for (const auto& entry : streams_) {
                    waiting.push_back(entry.first);
                }
                for (const std::uint32_t id : waiting) {
                    const auto found = streams_.find(id);
                    if (found != streams_.end()) {
                        flush_stream(found->first, found->second);
                    }
                }
                return true;
            }
            const auto found = streams_.find(frame.stream_id);
            if (found != streams_.end()) {
                if (!::tinyrpc::http2::internal::add_window(found->second.send_window, delta)) {
                    server_.errors_.fetch_add(1, std::memory_order_relaxed);
                    outgoing_ += ::tinyrpc::http2::internal::make_rst_stream(
                        frame.stream_id, ::tinyrpc::http2::internal::FrameError::FlowControl);
                    erase_stream(frame.stream_id);
                    return true;
                }
                flush_stream(found->first, found->second);
                return true;
            }
            if (!::tinyrpc::http2::internal::is_client_stream_id(frame.stream_id) ||
                frame.stream_id > last_peer_stream_) {
                // Flow control for a stream that does not exist says nothing about a window
                // this server keeps, so it is a framing mistake rather than a stale update.
                return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                       "WINDOW_UPDATE on an idle stream");
            }
            // A window update for a stream we already finished is harmless and ignored.
            return true;
        }

        bool handle_rst_stream(const ::tinyrpc::http2::internal::FrameHeader& frame,
                               BufferView payload) {
            const auto error = ::tinyrpc::http2::internal::parse_rst_stream(payload);
            if (!error.has_value()) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                       "RST_STREAM with a bad payload");
            }
            if (frame.stream_id == 0 ||
                !::tinyrpc::http2::internal::is_client_stream_id(frame.stream_id) ||
                frame.stream_id > last_peer_stream_) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                       "RST_STREAM on an idle stream");
            }
            server_.errors_.fetch_add(1, std::memory_order_relaxed);
            // The peer gave up on this call. A handler already running for it can see that through
            // its context and stop early, and the answer it would have produced is dropped when it
            // arrives, because the stream is no longer there to receive it. A streaming handler is
            // parked in recv(), so the cancellation is what wakes it -- and it stays the reason it
            // reports, whatever the erasure below adds.
            const auto cancelled = streams_.find(frame.stream_id);
            if (cancelled != streams_.end() && cancelled->second.context != nullptr) {
                cancelled->second.context->cancel();
            }
            if (cancelled != streams_.end() && cancelled->second.call != nullptr) {
                cancelled->second.call->abandon(ErrorCode::RPC_CANCELLED);
            }
            erase_stream(frame.stream_id);
            return true;
        }

        bool handle_headers(const ::tinyrpc::http2::internal::FrameHeader& frame,
                            BufferView payload) {
            if (frame.stream_id == 0) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                       "HEADERS on stream 0");
            }
            if (!::tinyrpc::http2::internal::is_client_stream_id(frame.stream_id)) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                       "HEADERS on a server initiated stream");
            }
            if (frame.stream_id <= last_peer_stream_) {
                // Two causes, one verdict: a stream identifier that went backwards, or a second
                // HEADERS on a stream already open. A unary call carries no trailers, so the
                // second HEADERS is not something this endpoint can act on either way.
                return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                       "stream identifier did not increase");
            }
            if (header_block_open_) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                       "HEADERS inside a header block");
            }
            last_peer_stream_ = frame.stream_id;
            const auto fragment = ::tinyrpc::http2::internal::header_fragment(frame, payload);
            if (!fragment.has_value()) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                       "malformed HEADERS");
            }
            header_block_open_ = true;
            header_block_stream_ = frame.stream_id;
            header_block_end_stream_ = ::tinyrpc::http2::internal::has_flag(
                frame, ::tinyrpc::http2::internal::FLAG_END_STREAM);
            // A HEADERS frame may name a stream its own priority depends on. That is
            // ruled on once the block has been decoded; until then the block is still a
            // request in progress.
            header_block_self_dependency_ =
                fragment.value().has_priority &&
                fragment.value().priority.stream_dependency == frame.stream_id;
            header_block_.assign(fragment.value().bytes.as_string_view());
            continuations_ = 0;
            if (!::tinyrpc::http2::internal::has_flag(
                    frame, ::tinyrpc::http2::internal::FLAG_END_HEADERS)) {
                return true;
            }
            return finish_header_block();
        }

        bool handle_continuation(const ::tinyrpc::http2::internal::FrameHeader& frame,
                                 BufferView payload) {
            if (!header_block_open_ || frame.stream_id != header_block_stream_) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                       "stray CONTINUATION");
            }
            if (++continuations_ > HTTP2_MAX_CONTINUATION_COUNT) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::EnhanceYourCalm,
                                       "header block too fragmented");
            }
            const auto fragment = ::tinyrpc::http2::internal::header_fragment(frame, payload);
            if (!fragment.has_value()) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                       "malformed CONTINUATION");
            }
            header_block_.append(fragment.value().bytes.as_string_view());
            if (header_block_.size() > MAX_HEADER_BLOCK_BYTES) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::EnhanceYourCalm,
                                       "header block too large");
            }
            if (!::tinyrpc::http2::internal::has_flag(
                    frame, ::tinyrpc::http2::internal::FLAG_END_HEADERS)) {
                return true;
            }
            return finish_header_block();
        }

        bool finish_header_block() {
            header_block_open_ = false;
            const std::uint32_t stream_id = header_block_stream_;
            const bool end_stream = header_block_end_stream_;
            const auto decoded = decoder_.decode(BufferView(header_block_));
            header_block_.clear();
            if (!decoded.has_value()) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::Compression,
                                       "HPACK block could not be decoded");
            }
            if (header_block_self_dependency_) {
                // RFC 9113 section 5.3.1: a stream cannot depend on itself. The block is
                // decoded first because the HPACK dynamic table is connection state, and
                // a skipped block would desynchronize every request after it; then the
                // stream alone is reset and the connection stays up.
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                outgoing_ += ::tinyrpc::http2::internal::make_rst_stream(
                    stream_id, ::tinyrpc::http2::internal::FrameError::Protocol);
                return true;
            }
            if (streams_.size() >= server_.options_.max_concurrent_streams) {
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                erase_stream(stream_id);
                outgoing_ += ::tinyrpc::http2::internal::make_rst_stream(
                    stream_id, ::tinyrpc::http2::internal::FrameError::RefusedStream);
                return true;
            }
            // A stream this endpoint promised not to answer, in the GOAWAY of a shutdown. It is
            // refused rather than opened and dropped later, because REFUSED_STREAM is what tells
            // the peer the call never ran and may be sent somewhere else.
            if (server_.draining_.load(std::memory_order_acquire) &&
                stream_id > goaway_last_stream_) {
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                outgoing_ += ::tinyrpc::http2::internal::make_rst_stream(
                    stream_id, ::tinyrpc::http2::internal::FrameError::RefusedStream);
                return true;
            }
            // The decoded list is not yet a request:
            // `::tinyrpc::http2::internal::parse_request_head` is where a repeated
            // `:path`, a field name with a capital letter or a `connection` header is refused,
            // and a peer that sends one has broken the protocol rather than made a bad call.
            const auto head = ::tinyrpc::http2::internal::parse_request_head(decoded.value());
            if (!head.has_value()) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                       "header list is not a request");
            }
            const bool created = streams_.find(stream_id) == streams_.end();
            Stream& stream = streams_[stream_id];
            if (created) {
                server_.open_streams_.fetch_add(1, std::memory_order_acq_rel);
                stream.recv_window = server_.options_.initial_stream_window_size;
            }
            stream.path = head.value().path;
            stream.metadata = head.value().metadata;
            stream.headers_done = true;
            stream.remote_closed = end_stream;
            stream.send_window = peer_.initial_window_size;
            last_peer_stream_ = std::max(last_peer_stream_, stream_id);

            if (head.value().method != "POST") {
                write_trailers_only(stream_id, GrpcStatus::Unimplemented,
                                    "gRPC methods answer POST");
                return true;
            }
            if (head.value().content_type.rfind(GRPC_CONTENT_TYPE, 0) != 0) {
                write_http_error(stream_id, 415);
                return true;
            }
            // A streaming route owns the call from its HEADERS on, before the first message,
            // exactly as a native stream starts from its START frame. Whatever the unary path
            // decided above -- method, content type, concurrency, GOAWAY -- has been decided for
            // this call too, and a route registered here is never dispatched as unary.
            if (const StreamRoute* stream_route = server_.resolve_stream(stream.path)) {
                if (!start_stream_call(stream_id, stream, *stream_route)) {
                    return true;
                }
                if (stream.remote_closed && stream.call != nullptr) {
                    stream.call->close_input();
                }
                return true;
            }
            if (stream.remote_closed) {
                dispatch(stream_id);
            }
            return true;
        }

        bool handle_data(const ::tinyrpc::http2::internal::FrameHeader& frame, BufferView payload) {
            if (frame.stream_id == 0) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                       "DATA on stream 0");
            }
            if (!::tinyrpc::http2::internal::is_client_stream_id(frame.stream_id) ||
                frame.stream_id > last_peer_stream_) {
                // A stream this endpoint never opened: the peer is sending a body for a call
                // that does not exist, and there is no stream to attribute it to.
                return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                       "DATA on an idle stream");
            }
            const auto found = streams_.find(frame.stream_id);
            if (found == streams_.end()) {
                // A frame for a stream we closed: the peer will learn from our RST_STREAM.
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            Stream& stream = found->second;
            if (!stream.headers_done) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                       "DATA before HEADERS");
            }
            if (stream.remote_closed) {
                // The peer already said END_STREAM on this stream; a body after that belongs to
                // no call, so the stream ends with the protocol's own verdict.
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                outgoing_ += ::tinyrpc::http2::internal::make_rst_stream(
                    frame.stream_id, ::tinyrpc::http2::internal::FrameError::StreamClosed);
                erase_stream(frame.stream_id);
                return true;
            }
            // Padding is part of the frame for flow control but not part of the message
            // (RFC 9113 section 6.9.1), so the windows see the whole payload and the body
            // sees what lies between the pad length and the padding.
            const auto stripped = ::tinyrpc::http2::internal::data_payload(frame, payload);
            if (!stripped.has_value()) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::Protocol,
                                       "DATA padding longer than the frame");
            }
            const BufferView data = stripped.value().data;
            const auto data_size = static_cast<std::int64_t>(payload.size());
            if (data_size > stream.recv_window) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::FlowControl,
                                       "DATA exceeds the stream receive window");
            }
            if (data_size > connection_recv_window_) {
                return fail_connection(::tinyrpc::http2::internal::FrameError::FlowControl,
                                       "DATA exceeds the connection receive window");
            }
            stream.recv_window -= data_size;
            connection_recv_window_ -= data_size;
            const auto credit = static_cast<std::uint32_t>(payload.size());
            // The connection window is returned on arrival so one slow stream cannot stall the
            // others sharing the connection; a streaming call's own window is returned when its
            // handler consumes the message (see `GrpcStream::recv`), which is the backpressure.
            if (stream.call == nullptr) {
                stream.pending_recv_credit += credit;
            }
            pending_connection_credit_ += credit;
            // A streaming call parses its own message boundaries out of the same buffer, so the
            // unary cap on the whole body does not apply: each message is bounded in feed_stream
            // and the buffer only ever holds the message that is still arriving.
            if (stream.call != nullptr) {
                stream.body.append(data.as_string_view());
                return feed_stream(frame.stream_id, stream, frame);
            }
            if (stream.body.size() + data.size() > HTTP2_MAX_STREAM_BODY_SIZE) {
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                outgoing_ += ::tinyrpc::http2::internal::make_rst_stream(
                    frame.stream_id, ::tinyrpc::http2::internal::FrameError::EnhanceYourCalm);
                erase_stream(frame.stream_id);
                return true;
            }
            stream.body.append(data.as_string_view());
            // Once the five byte prefix is in, the message's size is known. A message above the
            // limit is refused here with a gRPC status rather than reset, and rather than after
            // the stream has buffered the extra bytes its own, larger, budget allows: the peer
            // learns what is wrong while it still has a chance to send a smaller call.
            if (!stream.size_checked && stream.body.size() >= GRPC_PREFIX_SIZE) {
                stream.size_checked = true;
                const auto declared = peek_grpc_length(BufferView(stream.body));
                if (declared.has_value() && declared.value() > GRPC_MESSAGE_LIMIT) {
                    server_.errors_.fetch_add(1, std::memory_order_relaxed);
                    write_trailers_only(frame.stream_id, GrpcStatus::ResourceExhausted,
                                        "message larger than the endpoint accepts");
                    return true;
                }
            }
            if (::tinyrpc::http2::internal::has_flag(frame,
                                                     ::tinyrpc::http2::internal::FLAG_END_STREAM)) {
                stream.remote_closed = true;
                dispatch(frame.stream_id);
                return true;
            }
            // A route that answers on its first message does not wait for the half-close a
            // streaming client never sends. The message is complete when its own prefix says so
            // and nothing follows it, which is the same test `dispatch` applies -- asking it here
            // rather than loosening it there keeps a concatenated body refused on every route.
            if (stream.body.size() >= GRPC_PREFIX_SIZE &&
                server_.answers_on_first_message(stream.path)) {
                const auto declared = peek_grpc_length(BufferView(stream.body));
                if (declared.has_value() &&
                    stream.body.size() == GRPC_PREFIX_SIZE + declared.value()) {
                    dispatch(frame.stream_id);
                }
            }
            return true;
        }

        // Turns a complete request body into a handler call and a reply. Everything that can
        // refuse the call has already been decided; what is left is the message itself.
        void dispatch(std::uint32_t stream_id) {
            const auto found = streams_.find(stream_id);
            if (found == streams_.end()) {
                return;
            }
            if (found->second.dispatched) {
                return;
            }
            found->second.dispatched = true;
            server_.requests_.fetch_add(1, std::memory_order_relaxed);
            // The request share, answered the way this endpoint answers every other refusal of
            // a complete call: a gRPC status rather than a reset, because the peer is owed a
            // reason and RESOURCE_EXHAUSTED is the one that says the call never ran and may be
            // retried elsewhere. The stream ends with the trailers, like the size refusal below.
            if (!edge_.admit_request(steady_now_ms())) {
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                TINYRPC_LOG_WARN("http2 connection id=%llu refused: edge policy request quota",
                                 static_cast<unsigned long long>(id_));
                write_trailers_only(stream_id, GrpcStatus::ResourceExhausted,
                                    "the endpoint is shedding calls");
                return;
            }
            // The server's own verdict on size, independent of the prefix parser: the stream
            // budget is larger than the message budget, so a body can legitimately reach here
            // with more bytes than one message may carry, and the answer must not depend on a
            // helper that some later frame type stops calling.
            if (found->second.body.size() > GRPC_MESSAGE_LIMIT + GRPC_PREFIX_SIZE) {
                write_trailers_only(stream_id, GrpcStatus::ResourceExhausted,
                                    "message larger than the endpoint accepts");
                return;
            }
            const auto prefix = parse_grpc_prefix(BufferView(found->second.body));
            if (!prefix.has_value()) {
                write_trailers_only(stream_id, grpc_status_from_error(prefix.error()),
                                    to_string(prefix.error()));
                return;
            }
            if (found->second.body.size() < GRPC_PREFIX_SIZE + prefix.value().length) {
                write_trailers_only(stream_id, GrpcStatus::InvalidArgument,
                                    "message shorter than its prefix claims");
                return;
            }
            // A unary call carries exactly one message. Bytes after the one the prefix
            // describes are a second message or garbage, and either way the body is not
            // the request this endpoint reads; answering as if it were would tell the
            // peer that a concatenated body was understood.
            if (found->second.body.size() != GRPC_PREFIX_SIZE + prefix.value().length) {
                write_trailers_only(stream_id, GrpcStatus::InvalidArgument,
                                    "message longer than its prefix declares");
                return;
            }
            const auto handler = server_.resolve(found->second.path);
            if (handler == nullptr) {
                write_trailers_only(stream_id, GrpcStatus::Unimplemented,
                                    std::string("no handler for ") + found->second.path);
                return;
            }
            // A compressed body is decoded here, before anything downstream can read it as a
            // message. The prefix already said those bytes are not the message, so handing them
            // to a handler that parses protobuf would answer a transport question with a status
            // that blames the message.
            const std::string* encoding = metadata_value(found->second.metadata, "grpc-encoding");
            const auto compression = ::tinyrpc::http2::internal::decide_request_compression(
                prefix.value().compressed,
                encoding == nullptr ? std::string_view{} : std::string_view(*encoding),
                server_.options_.grpc_compression.encoding);
            if (compression.refusal != GrpcStatus::Ok) {
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                write_trailers_only(stream_id, compression.refusal, compression.reason);
                return;
            }
            const std::string_view wire_message =
                std::string_view(found->second.body)
                    .substr(GRPC_PREFIX_SIZE, prefix.value().length);
            Buffer unpacked_bytes;
            std::string_view message = wire_message;
            if (compression.decode) {
                // Bounded by the receiver, not by what the block claims: the compressed size was
                // already held to GRPC_MESSAGE_LIMIT by the prefix parser, and this is the second
                // half of the same budget -- what it expands into.
                const auto unpacked = server_.options_.grpc_compression.compressor->decompress(
                    BufferView(wire_message.data(), wire_message.size()), GRPC_MESSAGE_LIMIT,
                    unpacked_bytes);
                if (!unpacked) {
                    server_.errors_.fetch_add(1, std::memory_order_relaxed);
                    // The peer can act on one of these and not the other: a block that expands
                    // past the limit may be sent smaller, a block that is not valid at all may
                    // not be retried unchanged.
                    if (unpacked.error() == ErrorCode::LIMIT_EXCEEDED) {
                        write_trailers_only(
                            stream_id, GrpcStatus::ResourceExhausted,
                            "decompressed message larger than the endpoint accepts");
                    } else {
                        write_trailers_only(stream_id, GrpcStatus::Internal,
                                            "malformed compressed message");
                    }
                    return;
                }
                message = unpacked_bytes.view().as_string_view();
            }
            GrpcRequest request;
            request.path = found->second.path;
            request.message.assign(message.data(), message.size());
            for (const auto& entry : found->second.metadata) {
                request.metadata.push_back(HeaderField{entry.first, entry.second});
            }
            if (!arm_deadline(stream_id, request, found->second)) {
                return;
            }
            begin_call(stream_id, handler, std::move(request));
        }

        // The budget this call itself asks for: its own `grpc-timeout`, which is part of the
        // protocol and therefore always obeyed, and the endpoint's default, which is off unless
        // configured. Zero means no deadline, and that stays the cheap path: nothing armed, no
        // sweep work, nothing for the handler to watch.
        //
        // INVALID_ARGUMENT is a malformed header. The caller answers it, because a budget that
        // cannot be read is better refused now than discovered by a peer that waits forever.
        Expected<std::uint32_t> call_budget_ms(
            const std::vector<std::pair<std::string, std::string>>& metadata) const {
            for (const auto& entry : metadata) {
                if (entry.first == "grpc-timeout") {
                    return ::tinyrpc::http2::internal::parse_grpc_timeout(entry.second);
                }
            }
            return server_.options_.default_call_deadline_ms;
        }

        // Arms the deadline a unary call is answered against, if it has one. False means the call
        // was answered here and dispatch must stop: a malformed header, or a clock that would not
        // start, both of which are better said now than discovered by a peer that waits forever.
        bool arm_deadline(std::uint32_t stream_id, GrpcRequest& request, Stream& stream) {
            const auto budget_ms = call_budget_ms(stream.metadata);
            if (!budget_ms.has_value()) {
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                write_trailers_only(stream_id, GrpcStatus::InvalidArgument,
                                    "malformed grpc-timeout");
                return false;
            }
            if (budget_ms.value() == 0) {
                return true;
            }
            if (!server_.ensure_clock().has_value()) {
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                write_trailers_only(stream_id, GrpcStatus::Internal,
                                    "the endpoint could not arm the call deadline");
                return false;
            }
            stream.deadline_ms = steady_now_ms() + budget_ms.value();
            ++armed_deadlines_;
            // A shared owner, not a pointer into the stream: the answer can outlive the stream it
            // belongs to, and the handler must not be reading freed memory when it does.
            stream.context = std::shared_ptr<CallContext>(new CallContext(stream.deadline_ms));
            request.context = stream.context;
            return true;
        }

        // The same budget for a streaming call, which has no unary reply to hand a context to: the
        // instant reaches the handler through `GrpcStream::deadline_ms()`, and the sweep ends the
        // call if it runs past. Armed before the handler starts, so no work happens under a
        // deadline nobody is watching.
        bool arm_stream_deadline(std::uint32_t stream_id, Stream& stream,
                                 const std::shared_ptr<GrpcStream::State>& call) {
            const auto budget_ms = call_budget_ms(stream.metadata);
            if (!budget_ms.has_value()) {
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                write_trailers_only(stream_id, GrpcStatus::InvalidArgument,
                                    "malformed grpc-timeout");
                return false;
            }
            if (budget_ms.value() == 0) {
                return true;
            }
            if (!server_.ensure_clock().has_value()) {
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                write_trailers_only(stream_id, GrpcStatus::Internal,
                                    "the endpoint could not arm the call deadline");
                return false;
            }
            stream.deadline_ms = steady_now_ms() + budget_ms.value();
            ++armed_deadlines_;
            call->deadline_ms = stream.deadline_ms;
            return true;
        }

        // Runs the handler, or hands it to the pool, and answers the stream either way. The
        // request is a value of its own by now, so nothing here reads the connection's buffers
        // once the call may be running on another thread.
        void begin_call(std::uint32_t stream_id, const Handler* handler, GrpcRequest request) {
            const auto pool = server_.options_.handler_pool;
            if (pool == nullptr) {
                bool threw = false;
                const GrpcReply reply = run_handler(*handler, request, threw);
                if (threw) {
                    server_.errors_.fetch_add(1, std::memory_order_relaxed);
                }
                write_reply(stream_id, reply);
                return;
            }
            // The connection id rather than a pointer: the reply comes back through the server,
            // which looks the connection up again and finds nothing if it has since gone. Calls in
            // flight share the peer's max_concurrent_streams share, so a connection cannot hold
            // more handlers than it has streams.
            const std::uint64_t connection_id = id_;
            Http2Server* server = &server_;
            const std::shared_ptr<OffloadGate> gate = server_.offload_gate_;
            const auto submitted = pool->submit(
                [server, gate, connection_id, stream_id, handler, request = std::move(request)] {
                    // A throwing handler is answered like any other refusal -- as a status rather
                    // than an exception escaping into a worker's loop -- and the reply travels back
                    // the same way a successful one does, so nothing writes to a socket from here.
                    bool threw = false;
                    const GrpcReply reply = run_handler(*handler, request, threw);
                    std::lock_guard<std::mutex> lock(gate->mutex);
                    if (!gate->alive) {
                        return;
                    }
                    // The write belongs to the reactor: it owns the connection table, the output
                    // buffer and the HPACK encoder. This task only hands the answer over, and the
                    // throw is counted there too, because this thread must not reach into the
                    // server to bump a counter it may already have outlived.
                    server->driver_holder_.get().post(
                        [server, gate, connection_id, stream_id, threw, reply] {
                            std::lock_guard<std::mutex> held(gate->mutex);
                            if (!gate->alive) {
                                return;
                            }
                            server->on_offloaded_reply(connection_id, stream_id, reply, threw);
                        });
                });
            if (!submitted.has_value()) {
                server_.shed_calls_.fetch_add(1, std::memory_order_relaxed);
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                TINYRPC_LOG_WARN(
                    "http2 connection id=%llu stream %u shed: handler pool refused the call (%s)",
                    static_cast<unsigned long long>(connection_id), stream_id,
                    std::string(to_string(submitted.error())).c_str());
                write_trailers_only(stream_id, GrpcStatus::ResourceExhausted,
                                    "the endpoint is shedding calls");
                return;
            }
            server_.offloaded_calls_.fetch_add(1, std::memory_order_relaxed);
        }

        // One handler call, on whichever thread runs it. The try/catch is the boundary that keeps
        // a throwing handler from taking that thread down with it, and it answers with a status
        // rather than a throw for the same reason: on a worker there is no stream to write to.
        // `threw` is reported out instead of counted here, because this may run on a connection
        // that has already been closed.
        static GrpcReply run_handler(const Handler& handler, const GrpcRequest& request,
                                     bool& threw) {
            try {
                return handler(request);
            } catch (const std::exception& error) {
                threw = true;
                TINYRPC_LOG_ERROR("http2 handler %s threw: %s", request.path.c_str(), error.what());
            } catch (...) {
                threw = true;
                TINYRPC_LOG_ERROR("http2 handler %s threw an unknown exception",
                                  request.path.c_str());
            }
            GrpcReply refused;
            refused.status = GrpcStatus::Internal;
            refused.status_message = "handler threw an exception";
            return refused;
        }

        // The value of one request header, or null when it did not arrive. Request header names
        // reach this endpoint already folded to lowercase by parse_request_head, and gRPC defines
        // one of each, so the first match is the whole answer.
        static const std::string* metadata_value(
            const std::vector<std::pair<std::string, std::string>>& metadata,
            std::string_view name) {
            for (const auto& entry : metadata) {
                if (entry.first == name) {
                    return &entry.second;
                }
            }
            return nullptr;
        }

        // Reply metadata is a handler's claim that each entry is a valid header field. One
        // that is not -- an empty or uppercase name, a pseudo-header, a field the connection
        // owns, a value with a line break -- would put a malformed header on the wire, and
        // a real client treats the whole response as broken because of it. The endpoint
        // also owns `content-type` and the status fields: a second one from the handler
        // would contradict the reply it describes. Such an entry is dropped and counted;
        // the call's own answer is not withheld for it.
        static bool is_sendable_metadata(const std::pair<std::string, std::string>& entry) {
            const std::string& name = entry.first;
            if (!::tinyrpc::http2::internal::is_valid_field_name(name) ||
                ::tinyrpc::http2::internal::is_connection_specific(name)) {
                return false;
            }
            if (name == "content-type" || name == "content-length" || name == "grpc-encoding" ||
                name == "grpc-status" || name == "grpc-message") {
                return false;
            }
            return ::tinyrpc::http2::internal::is_valid_field_value(entry.second);
        }

        void append_reply_metadata(
            std::vector<std::pair<std::string, std::string>>& headers,
            const std::vector<std::pair<std::string, std::string>>& metadata) {
            for (const auto& entry : metadata) {
                if (is_sendable_metadata(entry)) {
                    headers.push_back(entry);
                    continue;
                }
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                TINYRPC_LOG_WARN("http2 reply metadata entry %s is not a valid header; dropped",
                                 entry.first.c_str());
            }
        }

        // Starts the handler a streaming route registered for this call. False when the call was
        // answered here instead, which happens when there is nowhere to run a handler that may
        // block: recv() waits, and the reactor has one job.
        bool start_stream_call(std::uint32_t stream_id, Stream& stream, const StreamRoute& route) {
            const auto pool = server_.options_.handler_pool;
            if (pool == nullptr) {
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                write_trailers_only(stream_id, GrpcStatus::Internal,
                                    "streaming routes need a handler pool");
                return false;
            }
            // A unary method declared on the streaming table: the caller opened a stream on a
            // path whose shape is one message in and one message out, and it learns that now
            // instead of from a conversation that cannot end well.
            if (route.kind == GrpcMethodKind::Unary) {
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                write_trailers_only(stream_id, GrpcStatus::Unimplemented,
                                    "a unary method has no stream shape");
                return false;
            }
            auto call = std::make_shared<GrpcStream::State>();
            call->path = stream.path;
            call->stream_id = stream_id;
            call->metadata = stream.metadata;
            call->kind = route.kind;
            // The shape, as the two limits the directions are held to. The steering is here, on
            // the transport, because it is the only layer that sees the frames a handler cannot.
            if (route.kind == GrpcMethodKind::ServerStreaming) {
                call->request_limit = 1;
            } else if (route.kind == GrpcMethodKind::ClientStreaming) {
                call->answer_limit = 1;
            }
            if (!arm_stream_deadline(stream_id, stream, call)) {
                return false;
            }
            // Two ways back to the socket, both of them a post: the write belongs to the reactor
            // that owns the connection, and a worker must not touch its buffers.
            const std::uint64_t connection_id = id_;
            Http2Server* server = &server_;
            const std::shared_ptr<OffloadGate> gate = server_.offload_gate_;
            call->emit = [server, gate, connection_id, stream_id](std::string payload) {
                std::lock_guard<std::mutex> lock(gate->mutex);
                if (!gate->alive) {
                    return false;
                }
                server->driver_holder_.get().post(
                    [server, gate, connection_id, stream_id, payload = std::move(payload)] {
                        std::lock_guard<std::mutex> held(gate->mutex);
                        if (!gate->alive) {
                            return;
                        }
                        server->on_offloaded_stream_message(connection_id, stream_id, payload);
                    });
                return true;
            };
            call->end = [server, gate, connection_id, stream_id](ErrorCode error) {
                std::lock_guard<std::mutex> lock(gate->mutex);
                if (!gate->alive) {
                    return false;
                }
                server->driver_holder_.get().post([server, gate, connection_id, stream_id, error] {
                    std::lock_guard<std::mutex> held(gate->mutex);
                    if (!gate->alive) {
                        return;
                    }
                    server->on_offloaded_stream_end(connection_id, stream_id, error);
                });
                return true;
            };
            // Credit for a consumed message: posted like the two writes, because the window and
            // the frames it produces belong to the reactor that owns the connection.
            call->credit = [server, gate, connection_id, stream_id](std::size_t bytes) {
                std::lock_guard<std::mutex> lock(gate->mutex);
                if (!gate->alive) {
                    return;
                }
                server->driver_holder_.get().post([server, gate, connection_id, stream_id, bytes] {
                    std::lock_guard<std::mutex> held(gate->mutex);
                    if (!gate->alive) {
                        return;
                    }
                    server->on_offloaded_stream_credit(connection_id, stream_id, bytes);
                });
            };
            stream.call = call;
            const auto submitted = pool->submit([handler = route.handler, call] {
                try {
                    handler(GrpcStream(call));
                } catch (const std::exception& error) {
                    TINYRPC_LOG_ERROR("stream handler for %s threw: %s", call->path.c_str(),
                                      error.what());
                    (void)GrpcStream(call).fail(ErrorCode::INTERNAL_ERROR);
                    return;
                } catch (...) {
                    TINYRPC_LOG_ERROR("stream handler for %s threw an unknown exception",
                                      call->path.c_str());
                    (void)GrpcStream(call).fail(ErrorCode::INTERNAL_ERROR);
                    return;
                }
                // Returning without a verdict ends the stream with OK, the contract a native
                // stream handler already has. A handler that adopted the stream ended it
                // elsewhere, on another thread and possibly after this one returned.
                if (!GrpcStream(call).adopted()) {
                    (void)GrpcStream(call).finish();
                }
            });
            if (!submitted.has_value()) {
                server_.shed_calls_.fetch_add(1, std::memory_order_relaxed);
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                stream.call.reset();
                write_trailers_only(stream_id, GrpcStatus::ResourceExhausted,
                                    "the endpoint is shedding calls");
                return false;
            }
            server_.offloaded_calls_.fetch_add(1, std::memory_order_relaxed);
            return true;
        }

        // One DATA frame for a streaming call. Every message the prefix completes is handed to the
        // handler, and the peer's END_STREAM closes the input without ending the call: a
        // server-streaming handler answers after its caller has finished sending.
        bool feed_stream(std::uint32_t stream_id, Stream& stream,
                         const ::tinyrpc::http2::internal::FrameHeader& frame) {
            while (stream.body.size() >= GRPC_PREFIX_SIZE) {
                const auto prefix = parse_grpc_prefix(BufferView(stream.body));
                if (!prefix.has_value()) {
                    server_.errors_.fetch_add(1, std::memory_order_relaxed);
                    return refuse_stream(stream_id, stream, ErrorCode::INVALID_ARGUMENT,
                                         "malformed message prefix");
                }
                if (prefix.value().compressed) {
                    // Compressed streaming messages are refused rather than decoded: the stream
                    // path has no bounded decoder behind it, and a half-supported flag would let a
                    // peer believe the call worked. The status asks it to retry without the bit,
                    // which the unary path answers normally.
                    return refuse_stream(stream_id, stream, ErrorCode::NOT_SUPPORTED,
                                         "compressed streaming messages are not supported yet");
                }
                if (prefix.value().length > GRPC_MESSAGE_LIMIT) {
                    return refuse_stream(stream_id, stream, ErrorCode::LIMIT_EXCEEDED,
                                         "message larger than the endpoint accepts");
                }
                if (stream.body.size() < GRPC_PREFIX_SIZE + prefix.value().length) {
                    break;
                }
                const std::size_t framed = GRPC_PREFIX_SIZE + prefix.value().length;
                Buffer message{
                    BufferView(stream.body).subview(GRPC_PREFIX_SIZE, prefix.value().length)};
                stream.body.erase(0, framed);
                if (!stream.call->accepts_another_request()) {
                    return refuse_stream(stream_id, stream, ErrorCode::INVALID_ARGUMENT,
                                         "this method takes one request message");
                }
                if (!stream.call->push(std::move(message), framed)) {
                    return refuse_stream(stream_id, stream, ErrorCode::RESOURCE_EXHAUSTED,
                                         "the handler is not reading its stream");
                }
            }
            if (::tinyrpc::http2::internal::has_flag(frame,
                                                     ::tinyrpc::http2::internal::FLAG_END_STREAM)) {
                stream.remote_closed = true;
                if (stream.call != nullptr) {
                    stream.call->close_input();
                }
            }
            return true;
        }

        // Ends a streaming call that this endpoint refuses: the handler is told why, the peer gets
        // the status, and the stream is gone from the table in both directions.
        bool refuse_stream(std::uint32_t stream_id, Stream& stream, ErrorCode error,
                           std::string_view message) {
            if (stream.call != nullptr) {
                stream.call->abandon(error);
            }
            write_trailers_only(stream_id, grpc_status_from_error(error), message);
            return true;
        }

        // Reactor thread: one message the handler queued. False when the stream is no longer here,
        // which is the ordinary race with a reset and not an error worth a frame. How much a
        // handler may hold ahead of the peer's window is decided in `GrpcStream::send`, before the
        // post, because that is the only place a refusal can still reach the handler.
        bool write_stream_message(std::uint32_t stream_id, const std::string& payload) {
            const auto found = streams_.find(stream_id);
            if (found == streams_.end()) {
                server_.dropped_replies_.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            Stream& stream = found->second;
            if (stream.trailers_sent) {
                server_.dropped_replies_.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            stream.pending.append(payload);
            flush_stream(stream_id, stream);
            return true;
        }

        // Reactor thread: the handler consumed a message, so the peer may spend that much of its
        // window again. Answered for a stream that is still here and still owes a reason to read:
        // after the peer's END there is nothing left for it to send, and credit for a stream that
        // has gone is a frame about a call that no longer exists.
        bool release_stream_credit(std::uint32_t stream_id, std::size_t bytes) {
            if (bytes == 0) {
                return false;
            }
            const auto found = streams_.find(stream_id);
            if (found == streams_.end()) {
                return false;
            }
            Stream& stream = found->second;
            if (stream.remote_closed) {
                return false;
            }
            const auto granted = static_cast<std::uint32_t>(bytes);
            stream.recv_window += static_cast<std::int64_t>(granted);
            outgoing_ += ::tinyrpc::http2::internal::make_window_update(stream_id, granted);
            return true;
        }

        // Reactor thread: the handler ended the call. The trailers are what a peer waits for, so
        // they go out even when nothing was written before them.
        bool end_stream_call(std::uint32_t stream_id, ErrorCode error) {
            const auto found = streams_.find(stream_id);
            if (found == streams_.end()) {
                return false;
            }
            Stream& stream = found->second;
            if (stream.trailers_sent) {
                return false;
            }
            stream.trailers = reply_trailers(grpc_status_from_error(error),
                                             error == ErrorCode::OK ? "" : to_string(error), {});
            flush_stream(stream_id, stream);
            return true;
        }

        void write_reply(std::uint32_t stream_id, const GrpcReply& reply) {
            if (reply.status != GrpcStatus::Ok && reply.message.empty()) {
                // Trailers-Only still carries the rich status: it is the same answer stated in
                // one frame instead of three, and a peer reading it learns exactly as much.
                write_trailers_only(stream_id, reply.status, reply.status_message,
                                    reply.status_details);
                return;
            }
            // The stream is looked up before anything is encoded, because a reply can arrive after
            // the peer reset the stream -- a handler that ran on the pool outlives the stream it
            // was started for -- and a HEADERS frame for a stream this endpoint no longer has
            // would be a frame about a call that no longer exists.
            if (closed_) {
                return;
            }
            const auto found = streams_.find(stream_id);
            if (found == streams_.end()) {
                server_.dropped_replies_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            Stream& stream = found->second;
            if (stream.trailers_sent) {
                server_.dropped_replies_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            // The handler came back after its deadline. An inline handler could not be swept while
            // it held the reactor, so this is where its lateness is noticed: the answer it produced
            // is dropped and the stream is answered DEADLINE_EXCEEDED in its place, because two
            // answers on one stream is worse than the one the peer is entitled to.
            if (stream.deadline_ms != 0 && steady_now_ms() >= stream.deadline_ms) {
                if (stream.context != nullptr) {
                    stream.context->cancel();
                }
                server_.dropped_replies_.fetch_add(1, std::memory_order_relaxed);
                server_.expire_call(id_, stream_id);
                return;
            }
            // The reply encoding follows from three facts and nothing else: what the caller said
            // it accepts, what this endpoint speaks, and whether the message is worth the
            // wrapper. A caller that never sent `grpc-accept-encoding` -- every client this build
            // ships -- keeps getting exactly the plain reply it always got.
            const std::string* accept = metadata_value(stream.metadata, "grpc-accept-encoding");
            const std::string_view chosen_encoding =
                ::tinyrpc::http2::internal::choose_reply_encoding(
                    accept == nullptr ? std::string_view{} : std::string_view(*accept),
                    server_.options_.grpc_compression.encoding, reply.message.size());
            std::string pending_message = reply.message;
            bool compressed = false;
            if (!::tinyrpc::http2::internal::is_identity_encoding(chosen_encoding)) {
                Buffer packed;
                const auto packed_result = server_.options_.grpc_compression.compressor->compress(
                    BufferView(reply.message), packed);
                if (packed_result) {
                    pending_message.assign(packed.view().as_string_view());
                    compressed = true;
                } else {
                    // Compression is an optimisation, not part of the answer, so a refuser does
                    // not fail the call. The header and the flag stay consistent with the bytes
                    // that actually go out -- both say identity -- and the shortfall is counted.
                    server_.errors_.fetch_add(1, std::memory_order_relaxed);
                    TINYRPC_LOG_WARN("http2 reply for %s not compressible as %s; sent as identity",
                                     stream.path.c_str(),
                                     server_.options_.grpc_compression.encoding.c_str());
                }
            }
            std::vector<std::pair<std::string, std::string>> headers{
                {":status", "200"},
                {"content-type", std::string(GRPC_CONTENT_TYPE)},
                {"grpc-encoding",
                 compressed ? std::string(chosen_encoding) : std::string("identity")},
            };
            append_reply_metadata(headers, reply.metadata);
            const std::string block = encoder_.encode(headers);
            ::tinyrpc::http2::internal::append_frame(
                outgoing_, ::tinyrpc::http2::internal::FrameType::Headers,
                ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream_id, block);
            stream.pending = encode_grpc_message(BufferView(pending_message), compressed);
            stream.trailers =
                reply_trailers(reply.status, reply.status_message, reply.status_details);
            flush_stream(stream_id, stream);
        }

        // The trailers one reply carries, rich status included when it fits.
        //
        // A Status past GRPC_STATUS_DETAILS_MAX_BYTES is dropped whole and counted, the way a
        // reply metadata entry that is not a header is: the code and the message are still a
        // complete answer, whereas a truncated protobuf decodes to a different, wrong one.
        std::vector<std::pair<std::string, std::string>> reply_trailers(
            GrpcStatus status, std::string_view message,
            const std::vector<GrpcStatusDetail>& details) {
            if (details.empty() || grpc_status_details_fit(status, message, details)) {
                return grpc_trailers(status, message, details);
            }
            server_.errors_.fetch_add(1, std::memory_order_relaxed);
            TINYRPC_LOG_WARN("http2 reply carries a status details value past %zu bytes; dropped",
                             GRPC_STATUS_DETAILS_MAX_BYTES);
            return grpc_trailers(status, message);
        }

        void write_trailers_only(std::uint32_t stream_id, GrpcStatus status,
                                 std::string_view message,
                                 const std::vector<GrpcStatusDetail>& details = {}) {
            std::vector<std::pair<std::string, std::string>> headers{
                {":status", "200"},
                {"content-type", std::string(GRPC_CONTENT_TYPE)},
            };
            for (auto& trailer : reply_trailers(status, message, details)) {
                headers.push_back(std::move(trailer));
            }
            const std::string block = encoder_.encode(headers);
            ::tinyrpc::http2::internal::append_frame(
                outgoing_, ::tinyrpc::http2::internal::FrameType::Headers,
                ::tinyrpc::http2::internal::FLAG_END_HEADERS |
                    ::tinyrpc::http2::internal::FLAG_END_STREAM,
                stream_id, block);
            erase_stream(stream_id);
        }

        // A plain HTTP failure, for a request that is not a gRPC call at all: no
        // grpc-status, because the peer is not speaking gRPC.
        void write_http_error(std::uint32_t stream_id, int status) {
            server_.errors_.fetch_add(1, std::memory_order_relaxed);
            std::vector<std::pair<std::string, std::string>> headers{
                {":status", std::to_string(status)},
                {"content-length", "0"},
            };
            const std::string block = encoder_.encode(headers);
            ::tinyrpc::http2::internal::append_frame(
                outgoing_, ::tinyrpc::http2::internal::FrameType::Headers,
                ::tinyrpc::http2::internal::FLAG_END_HEADERS |
                    ::tinyrpc::http2::internal::FLAG_END_STREAM,
                stream_id, block);
            erase_stream(stream_id);
        }

        // DATA consumes the receive window as it arrives. Credit is handed back only after
        // the current input batch has been parsed, so a burst cannot spend credit it has
        // not been granted yet; after acceptance, returning the credit lets a body larger
        // than the initial window continue across reads.
        void return_receive_credit() {
            if (pending_connection_credit_ > 0) {
                outgoing_ +=
                    ::tinyrpc::http2::internal::make_window_update(0, pending_connection_credit_);
                connection_recv_window_ += pending_connection_credit_;
                pending_connection_credit_ = 0;
            }
            for (auto& entry : streams_) {
                Stream& stream = entry.second;
                if (stream.pending_recv_credit == 0) {
                    continue;
                }
                outgoing_ += ::tinyrpc::http2::internal::make_window_update(
                    entry.first, stream.pending_recv_credit);
                stream.recv_window += stream.pending_recv_credit;
                stream.pending_recv_credit = 0;
            }
        }

        // Sends as much of a stream's pending DATA as both windows allow, then the trailers
        // once it is all out. Called when a reply is produced and again on every
        // WINDOW_UPDATE that could unblock it.
        void flush_stream(std::uint32_t stream_id, Stream& stream) {
            // A streaming answer has not written its HEADERS yet: the handler's first message or
            // its trailers trigger them here, so it never has to know that a gRPC reply is three
            // frames and not one.
            if (stream.call != nullptr && !stream.headers_sent) {
                stream.headers_sent = true;
                const std::vector<std::pair<std::string, std::string>> headers{
                    {":status", "200"},
                    {"content-type", std::string(GRPC_CONTENT_TYPE)},
                    {"grpc-encoding", "identity"},
                };
                const std::string block = encoder_.encode(headers);
                ::tinyrpc::http2::internal::append_frame(
                    outgoing_, ::tinyrpc::http2::internal::FrameType::Headers,
                    ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream_id, block);
            }
            while (!stream.pending.empty()) {
                const auto frame_limit = static_cast<std::int64_t>(peer_.max_frame_size);
                const auto pending = static_cast<std::int64_t>(stream.pending.size());
                const std::int64_t allowed =
                    std::min({stream.send_window, connection_window_, frame_limit, pending});
                if (allowed <= 0) {
                    return;
                }
                const auto length = static_cast<std::size_t>(allowed);
                ::tinyrpc::http2::internal::append_frame(
                    outgoing_, ::tinyrpc::http2::internal::FrameType::Data, 0, stream_id,
                    std::string_view(stream.pending.data(), length));
                stream.pending.erase(0, length);
                stream.send_window -= allowed;
                connection_window_ -= allowed;
                if (stream.call != nullptr) {
                    std::lock_guard<std::mutex> lock(stream.call->mutex);
                    stream.call->reserved_bytes -= length;
                }
            }
            if (stream.trailers_sent || stream.trailers.empty()) {
                return;
            }
            stream.trailers_sent = true;
            const std::string block = encoder_.encode(stream.trailers);
            ::tinyrpc::http2::internal::append_frame(
                outgoing_, ::tinyrpc::http2::internal::FrameType::Headers,
                ::tinyrpc::http2::internal::FLAG_END_HEADERS |
                    ::tinyrpc::http2::internal::FLAG_END_STREAM,
                stream_id, block);
            erase_stream(stream_id);
        }

        static constexpr std::size_t MAX_HEADER_BLOCK_BYTES = HTTP2_MAX_HEADER_LIST_SIZE * 4U;

        Http2Server& server_;
        std::uint64_t id_;
        std::unique_ptr<Transport> transport_;
        // The admitted connection this socket was charged as, kept per connection so a policy
        // swapped in mid-flight cannot be handed the release of a connection it never admitted.
        governance::EdgeConnection edge_;
        Buffer incoming_;
        std::string outgoing_;
        std::size_t out_offset_ = 0;
        std::size_t preface_matched_ = 0;
        std::size_t continuations_ = 0;
        std::uint32_t last_peer_stream_ = 0;
        std::uint64_t last_activity_ms_ = 0;
        // Set once the connection has failed and its ending is still queued, so the write side owns
        // the close from then on and `closing_deadline_ms_` bounds how long it may own it.
        bool closing_after_flush_ = false;
        std::uint64_t closing_deadline_ms_ = 0;
        std::int64_t connection_window_ = ::tinyrpc::http2::internal::DEFAULT_INITIAL_WINDOW_SIZE;
        std::int64_t connection_recv_window_ =
            ::tinyrpc::http2::internal::DEFAULT_INITIAL_WINDOW_SIZE;
        std::uint32_t pending_connection_credit_ = 0;
        ::tinyrpc::http2::internal::PeerSettings peer_;
        ::tinyrpc::http2::internal::HpackDecoder decoder_;
        ::tinyrpc::http2::internal::HpackEncoder encoder_;
        std::unordered_map<std::uint32_t, Stream> streams_;
        std::string header_block_;
        std::uint32_t header_block_stream_ = 0;
        // The id announced in GOAWAY, above which this endpoint answers nothing.
        std::uint32_t goaway_last_stream_ = 0;
        bool header_block_end_stream_ = false;
        bool header_block_self_dependency_ = false;
        bool header_block_open_ = false;
        bool preface_done_ = false;
        // The ALPN verdict has been asked and answered, so a second read does not ask again: the
        // negotiation cannot change, and a peer that passed keeps passing.
        bool alpn_checked_ = false;
        bool closed_ = false;
        // The keepalive probe this endpoint is waiting on, if any: set when the PING goes out,
        // cleared when the matching acknowledgement arrives. A connection has at most one in
        // flight, which is why the acknowledgement needs no sequence number of its own.
        bool probe_in_flight_ = false;
        std::uint64_t probe_sent_ms_ = 0;
        // The sweep asks a connection about its deadlines; that is the server's own question about
        // its own connection, so the answer does not have to be part of the class's public face.
        friend class Http2Server;
        // Streams on this connection that are waiting on a deadline. Zero is the common case and
        // lets the sweep skip the per-connection walk entirely.
        std::size_t armed_deadlines_ = 0;
        // The frame budget of RFC 9113 section 10.5: counters for the frames that cost
        // more to answer than to send, restarted every frame_budget_window_ms.
        std::uint64_t budget_window_start_ms_ = steady_now_ms();
        std::uint32_t pings_in_window_ = 0;
        std::uint32_t settings_in_window_ = 0;
        std::uint32_t empty_frames_in_window_ = 0;
        std::uint32_t continuations_in_window_ = 0;
        std::uint32_t priority_in_window_ = 0;
    };

    // The one ALPN verdict this listener applies, wherever a transport reaches it: its own accept
    // loop, or `adopt` from a mux. A protocol this endpoint does not speak is a refusal, and so is
    // an empty negotiation *over TLS* -- RFC 9113 section 3.2 makes `h2` the ALPN of `https`, so a
    // handshake that settled on nothing is a peer that declined. Plaintext negotiates nothing by
    // definition; there the same empty string means "h2c, prior knowledge" and must stay usable.
    bool alpn_admits(std::string_view negotiated) const noexcept {
        return ::tinyrpc::tls::alpn_permits_h2(negotiated) &&
               !(negotiated.empty() && tls_listener_);
    }

    bool accept_pending() {
        for (;;) {
            FdGuard accepted;
            const IoResult result = driver_holder_.get().accept(acceptor_->fd(), accepted);
            if (!result.ok() || !accepted.valid()) {
                if (result.would_block()) {
                    reap_closed();
                    return true;
                }
                if (result.interrupted()) {
                    continue;
                }
                return true;
            }
            if (connections_.size() >= SERVER_MAX_CONNECTION_COUNT) {
                TINYRPC_LOG_WARN("http2 server connection limit reached");
                continue;
            }
            const std::uint64_t id = next_id_++;
            // Before the transport, as on the HTTP/1 path: a peer over its share is refused
            // while the descriptor is still a bare accepted socket, so no record layer is built
            // for a connection that will never be served. `continue` drops the FdGuard.
            governance::EdgeConnection edge;
            if (options_.edge_policy != nullptr) {
                const std::string peer = tinyrpc::peer_text(accepted.get());
                edge =
                    governance::admit_edge(options_.edge_policy, peer, governance::edge_now_ms());
                if (!edge.valid()) {
                    TINYRPC_LOG_WARN("http2 connection from %s refused: edge policy quota",
                                     peer.empty() ? "unknown" : peer.c_str());
                    continue;
                }
            }
            // Asked per connection, not cached: a factory resolved once at start() would never
            // see a reload, and `#151` is the reload.
            const auto wired = resolve_tls(options_.tls, custom_layer_, tls::Endpoint::accept());
            if (!wired) {
                TINYRPC_LOG_ERROR("http2 connection refused: the [tls] wiring does not resolve");
                continue;
            }
            std::unique_ptr<Transport> transport;
            if (wired.value() != nullptr) {
                transport = (*wired.value())(std::move(accepted));
            } else {
                transport = std::make_unique<PlainTransport>(std::move(accepted));
            }
            if (transport == nullptr) {
                continue;
            }
            auto connection =
                std::make_unique<H2Connection>(*this, id, std::move(transport), std::move(edge));
            H2Connection* raw = connection.get();
            const auto added =
                driver_holder_.get().add(raw->fd(), raw, EventMask::READABLE | EventMask::EDGE);
            if (!added.has_value()) {
                TINYRPC_LOG_DEBUG("http2 reactor add failed fd=%d", raw->fd());
                continue;
            }
            TINYRPC_LOG_DEBUG("http2 accepted fd=%d id=%llu", raw->fd(),
                              static_cast<unsigned long long>(id));
            connections_.emplace(id, std::move(connection));
            live_connections_.fetch_add(1, std::memory_order_relaxed);
            (void)raw->flush_pending();
        }
    }

    void reap_closed() {
        for (auto iterator = connections_.begin(); iterator != connections_.end();) {
            if (!iterator->second->closed()) {
                ++iterator;
                continue;
            }
            iterator = connections_.erase(iterator);
            live_connections_.fetch_sub(1, std::memory_order_relaxed);
        }
    }

    // The one owner of the driver: the holder borrows it from the reactor or takes it from the
    // caller, and every use asks it, so there is no second reference to keep in step with it.
    ::tinyrpc::net::internal::IoDriverHolder driver_holder_;
    std::unique_ptr<Acceptor> acceptor_;
    std::unique_ptr<::tinyrpc::net::internal::PeriodicTimer> clock_;
    std::uint16_t port_ = 0;
    std::uint64_t next_id_ = 1;
    std::unordered_map<std::uint64_t, std::unique_ptr<H2Connection>> connections_;
    std::unordered_map<std::string, Handler> routes_;
    // Streaming routes, kept apart from the unary table: a path in here is answered by its stream
    // handler, and `resolve` is never asked about it.
    std::unordered_map<std::string, StreamRoute> stream_routes_;
    // The subset of `routes_` answered on the first complete message instead of on half-close:
    // a key rather than a second handler table, so the two cannot disagree about which paths
    // exist.
    std::unordered_set<std::string> answer_on_message_;
    // Kept as a vector, not a map: there are a handful, and the longest match has to be found
    // by comparison rather than by key lookup anyway.
    std::vector<std::pair<std::string, Handler>> prefix_routes_;
    std::vector<std::function<void()>> drain_observers_;
    Options options_;
    // Built once in prepare() from `options_.transport_factory`, so the accept path copies a
    // reference instead of allocating a `std::function` per handshake.
    tls::Custom custom_layer_;
    // Whether `prepare()` resolved a record layer for this listener: a peer that negotiated no
    // ALPN is refused on one of these and admitted on a plaintext one (h2c).
    bool tls_listener_ = false;
    std::atomic<metrics::Registry*> metrics_{nullptr};
    std::atomic<std::size_t> live_connections_{0};
    std::atomic<std::size_t> open_streams_{0};
    std::atomic<std::uint64_t> requests_{0};
    std::atomic<std::uint64_t> errors_{0};
    std::atomic<std::uint64_t> probes_sent_{0};
    std::atomic<std::uint64_t> probe_timeouts_{0};
    // A shared pointer rather than a member, so a task already queued on the pool can hold the gate
    // open long enough to find out that the server is gone, instead of reading freed memory to ask.
    std::shared_ptr<OffloadGate> offload_gate_ = std::make_shared<OffloadGate>();
    std::atomic<std::uint64_t> offloaded_calls_{0};
    std::atomic<std::uint64_t> dropped_replies_{0};
    std::atomic<std::uint64_t> shed_calls_{0};
    std::atomic<std::uint64_t> deadline_exceeded_{0};
    std::atomic<bool> draining_{false};
    std::atomic<bool> shutdown_started_{false};
};

}  // namespace tinyrpc::http2

#endif  // TINYRPC_HTTP2_SERVER_HPP