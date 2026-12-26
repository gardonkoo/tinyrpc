#ifndef TINYRPC_HTTP_HTTP_SERVER_HPP
#define TINYRPC_HTTP_HTTP_SERVER_HPP

#include <time.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/governance/edge_policy.hpp"
#include "tinyrpc/http/body.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_stream.hpp"
#include "tinyrpc/http/internal/content_coding.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/acceptor.hpp"
#include "tinyrpc/net/internal/periodic_timer.hpp"
#include "tinyrpc/net/internal/reactor_io_driver.hpp"
#include "tinyrpc/net/io_driver.hpp"
#include "tinyrpc/net/listener.hpp"
#include "tinyrpc/net/reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/net/tls/resolve.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/timer/timer_wheel.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc::http {

// Minimal HTTP/1.x server: routes on the method token, so every standard method and
// any extension token can be served (the admin plane registers GET and POST). A HEAD
// request answers whatever its GET route answers -- the body suppressed, the headers and
// the `Content-Length` kept -- a path that exists under another method answers 405 with
// `Allow`, and `OPTIONS` answers `Allow` without being registered. No inbound chunked
// request bodies: a body is buffered whole and bounded by the HTTP_MAX_* limits, so an
// oversized or malformed request gets a 4xx and the connection is dropped.
//
// Bytes travel through a Transport, not a raw descriptor: `Options::transport_factory`
// installs a record layer (a TLS context supplies one via
// `tls::make_transport_factory`) and everything above it -- parsing, routing,
// keep-alive, the timing wheel -- is the same code as plaintext. The factory
// returns null to drop the accepted socket.
//
// Connection reuse (keep-alive) is on by default and negotiated per request:
// HTTP/1.1 keeps the connection open unless the request carries
// `Connection: close`; HTTP/1.0 closes unless the request carries
// `Connection: keep-alive`. An idle reused connection is closed by a TimerWheel
// deadline, and a connection serves at most a configurable number of requests
// before its response carries `Connection: close`. Incomplete bytes stay in the
// connection buffer until the remainder arrives; nothing is dropped or parsed
// twice. Disable reuse with `Options::keep_alive_enabled = false` to restore
// the legacy one-request-per-connection behavior.
class HttpServer {
public:
    // A connection whose peer asked to stop speaking HTTP/1 after one request: an `Upgrade`,
    // or the `CONNECT` tunnel a proxy is asked for. The fields are the connection itself and
    // the bytes already read past the head -- those belong to whatever protocol starts there,
    // and a handover that re-read the socket would lose them.
    struct Upgrade {
        // What the peer asked for, and for whom. A reference into the connection, valid for
        // the call.
        const HttpRequest& request;
        std::unique_ptr<Transport> transport;
        std::string buffered;
    };

    // False means the callee could not use the connection and closed it. True means it owns
    // both the transport and the bytes; the server keeps neither.
    using UpgradeHandler = std::function<bool(Upgrade)>;

    // What this listener does with a response whose handler marked it compressible. Empty --
    // the default -- is identity only: no header is added, no compressor is called, and every
    // response is byte for byte what the handler wrote, which is what this server did before
    // the option existed. The same shape the gRPC half already uses, so a deployment that
    // configures one side configures the other with the same field.
    struct ContentCoding {
        // The coding token this endpoint produces, e.g. "gzip". One per server, not a list:
        // every response it serves is encoded the same way, so a caller's preference order
        // has exactly one item of this server's to choose from.
        std::string encoding{};
        // How to produce it. Injected rather than looked up by name so a header-only user of
        // this class never reaches the registry's out-of-line factory.
        std::shared_ptr<const codec::Compressor> compressor{};
        // Bodies under this many bytes travel plain even when a coding was agreed: the
        // framing costs more than the run of bytes it would remove.
        std::size_t min_body_size = HTTP_COMPRESSION_MIN_BODY_SIZE;
    };

    struct Options {
        // Master switch for connection reuse. When false every response carries
        // Connection: close and the socket closes after the response is out.
        bool keep_alive_enabled = true;
        // Idle gap before an open keep-alive connection is closed by the timer.
        std::uint32_t keep_alive_idle_timeout_ms = HTTP_KEEP_ALIVE_TIMEOUT_SECONDS * 1000U;
        // Maximum requests served on one reused connection; the response that
        // reaches the limit carries Connection: close.
        std::size_t max_requests_per_connection = HTTP_KEEP_ALIVE_MAX_REQUESTS_PER_CONNECTION;
        // Bounds applied while parsing a request. The defaults are the compile time
        // constants; a deployment that serves larger bodies raises `max_body_size` here
        // instead of rebuilding the library.
        HttpLimits limits{};
        // Builds the byte stream for an accepted socket. Empty means plain TCP; a
        // record layer installs its own and nothing above it -- parsing, keep-alive,
        // the timing wheel -- learns the difference. The same contract the RPC
        // connection manager already takes, so a TLS context plugs in unchanged.
        std::function<std::unique_ptr<Transport>(FdGuard)> transport_factory{};
        // Counts what one caller may hold and how fast one connection may ask. Null -- the
        // default -- means no policy at all: the global connection cap stays the only bound,
        // which is exactly the behaviour this option did not exist to change. A policy is
        // what turns "the process has a ceiling" into "one caller has a share".
        std::shared_ptr<governance::EdgePolicy> edge_policy{};
        // The `[tls]` section this listener serves with. Disabled -- the default -- keeps the
        // plaintext path byte for byte: no factory, no handshake, no branch above the transport.
        //
        // This is the field to set. `transport_factory` above stays as the advanced seam for a
        // caller that builds its own record layer, and setting both is refused when the server
        // starts rather than resolved by preference.
        tls::Assembly tls{};
        // Where a connection that asked to become something else goes. Empty -- the default --
        // means this server has nowhere to put it, and the request is answered 501: a switch
        // nobody honours is better refused than half-performed, because the bytes after the
        // head would then be parsed as HTTP by a peer that stopped sending HTTP.
        UpgradeHandler upgrade{};
        // How this listener encodes a response that opted in. See `ContentCoding`.
        ContentCoding content_coding{};
    };

    using Handler = std::function<HttpResponse(const HttpRequest&)>;

    // The other shape of an answer: the handler writes the head and the body as it goes, for
    // questions whose answer is not ready when the request arrives. See `HttpStream`.
    using StreamHandler = std::function<Expected<void>(const HttpRequest&, HttpStream&)>;

    explicit HttpServer(Reactor& reactor) : HttpServer(reactor, Options{}) {}

    HttpServer(Reactor& reactor, Options options)
        : driver_holder_(reactor), driver_(driver_holder_.get()), options_(std::move(options)) {}

    explicit HttpServer(IoDriver& driver) : HttpServer(driver, Options{}) {}

    HttpServer(IoDriver& driver, Options options)
        : driver_holder_(driver), driver_(driver_holder_.get()), options_(std::move(options)) {}

    ~HttpServer() { stop(); }

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    // Registers one handler per (method, path) pair. The path is matched exactly, once the
    // query string is stripped; `*` is the asterisk-form target `OPTIONS *` uses and the
    // only path that need not start with '/'. A refusal instead of an overwrite, because a
    // route table that quietly loses an entry only shows up as a 404 nobody can explain.
    Expected<void> route(HttpMethod method, std::string path, Handler handler) {
        const bool usable_path = !path.empty() && (path.front() == '/' || path == "*");
        if (method.empty() || !usable_path || !handler) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        const std::string token(method.token);
        if (serves(path, token)) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        routes_[path].emplace(token, std::move(handler));
        return make_ok();
    }

    // Registers a streaming answer for one (method, path) pair, under the same one-entry-per-
    // pair rule: the two kinds share a table so a path cannot quietly answer a verb twice and
    // `Allow` still names every verb either kind serves.
    Expected<void> route_stream(HttpMethod method, std::string path, StreamHandler handler) {
        const bool usable_path = !path.empty() && (path.front() == '/' || path == "*");
        if (method.empty() || !usable_path || !handler) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        const std::string token(method.token);
        if (serves(path, token)) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        stream_routes_[path].emplace(token, std::move(handler));
        return make_ok();
    }

    // Installs where an upgrade goes, for a listener that was built before its consumer
    // existed: a mux learns which HTTP/2 server takes the switched connections only after it
    // has been handed the HTTP/1 one.
    void set_upgrade_handler(UpgradeHandler handler) { options_.upgrade = std::move(handler); }

    Expected<void> start(std::string_view ip, std::uint16_t port) {
        const Expected<void> prepared = prepare();
        if (!prepared) {
            return prepared.error();
        }
        auto listener = listen_tcp(ip, port);
        if (!listener.has_value()) {
            return listener.error();
        }
        const std::uint16_t bound = listener->port();
        acceptor_ = std::make_unique<Acceptor>(driver_, std::move(*listener),
                                               [this] { return accept_pending(); });
        const Expected<void> started = acceptor_->start();
        if (!started.has_value()) {
            acceptor_.reset();
            return started.error();
        }
        port_ = bound;
        TINYRPC_LOG_INFO("http admin server listening on %s:%u", std::string(ip).c_str(), port_);
        return make_ok();
    }

    // Everything start() needs before it can serve a connection, minus the listener: the
    // timing wheel and the tick that advances it. A server whose socket someone else accepts
    // -- ProtocolMux, which answers HTTP/1 and HTTP/2 on one port -- calls this itself and
    // then hands connections over, because there is no listener here to open. Idempotent.
    Expected<void> prepare() {
        // Asked once here for two problems that are both better refused at startup than on the
        // first connection: a section beside a hand-built factory, and a client-side assembly
        // wired into a listener. The accept path below still asks per connection -- this call
        // decides nothing, it only refuses.
        custom_layer_ = options_.transport_factory
                            ? tls::Custom::from_factory(
                                  std::make_shared<const tls::Factory>(options_.transport_factory))
                            : tls::Custom{};
        const auto wired = resolve_tls(options_.tls, custom_layer_, tls::Endpoint::accept());
        if (!wired) {
            return wired.error();
        }
        if (clock_ != nullptr) {
            return make_ok();
        }
        auto clock = std::make_unique<::tinyrpc::net::internal::PeriodicTimer>(
            driver_, TIMER_WHEEL_TICK_MS, [this] {
                wheel_.advance(now_ms());
                // Reached at the top of a tick, never inside a connection callback: the
                // objects retired since the last one have no handler on the stack any more.
                reap_retired();
            });
        if (!clock->valid()) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        // Once, before the clock can arm anything: the wheel measures from the caller's
        // timeline, and re-anchoring it later would move the ground under its deadlines.
        wheel_.start(now_ms());
        clock_ = std::move(clock);
        return make_ok();
    }

    // What this server was configured with. `ProtocolMux` owns the listener and the
    // handshake for both arms, so it is the only place that can see that two of them claim
    // TLS at once -- and until now it held two bare pointers and could see nothing.
    const Options& options() const noexcept { return options_; }

    // Takes a connection another listener accepted and already identified as HTTP/1, together
    // with whatever bytes it read before deciding. The transport arrives past any handshake,
    // so this is the same path accept_pending() takes after its own transport_factory ran.
    // Takes the transport by reference and only takes ownership of it when the connection is
    // accepted: on a refusal the caller still holds it, so it can roll back the bookkeeping it
    // raised before the socket closes. Closing first would let the peer observe the refusal
    // while the mux still reported the connection as adopted.
    //
    // `edge` is the charge the caller already took for this socket, handed over so the
    // connection releases it when it ends. Re-admitting here would charge the same socket
    // twice; an empty handle means the accept point counted nothing, and nothing is released.
    bool adopt(std::unique_ptr<Transport>& transport, std::string_view preloaded,
               governance::EdgeConnection edge = {}) {
        if (transport == nullptr || clock_ == nullptr) {
            return false;
        }
        if (connections_.size() >= SERVER_MAX_CONNECTION_COUNT) {
            return false;
        }
        const std::uint64_t id = next_id_++;
        auto connection =
            std::make_unique<HttpConnection>(*this, id, std::move(transport), std::move(edge));
        HttpConnection* raw = connection.get();
        const auto added = driver_.add(raw->fd(), raw, EventMask::READABLE | EventMask::EDGE);
        if (!added.has_value()) {
            TINYRPC_LOG_DEBUG("http reactor add failed fd=%d", raw->fd());
            transport = connection->release_transport();
            return false;
        }
        connections_.emplace(id, std::move(connection));
        live_connections_.fetch_add(1, std::memory_order_relaxed);
        arm_idle_timer(id);
        // Fed last: a connection that finishes during this call is closed, and the map entry
        // has to exist first so the idle timer and the counters see it. `feed` answers whether
        // the connection is still open, not whether it was adopted -- a peer whose request was
        // answered and closed (a `Connection: close` one, typically) has been served, so this
        // returns true either way.
        (void)raw->feed(preloaded);
        return true;
    }

    // Reactor thread only, or after the reactor loop has stopped: it unregisters
    // descriptors and tears down connections, so it must not race the reactor
    // dispatching those same connections.
    void stop() {
        if (acceptor_ != nullptr) {
            acceptor_->close();
            acceptor_.reset();
        }
        clock_.reset();
        wheel_.clear();
        for (auto& entry : connections_) {
            entry.second->close();
        }
        connections_.clear();
        retired_.clear();
        live_connections_.store(0, std::memory_order_relaxed);
        port_ = 0;
    }

    // Stops serving new requests and waits up to `grace` for responses that are
    // already being written. Requests that arrive while draining get a 503.
    // The listener and sockets stay open until the reactor owner calls stop(),
    // because HttpServer never owns its reactor. Idempotent.
    void drain(std::chrono::milliseconds grace) {
        if (shutdown_started_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        draining_.store(true, std::memory_order_release);
        const auto deadline = std::chrono::steady_clock::now() + grace;
        while (active_requests_.load(std::memory_order_acquire) > 0 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const std::uint32_t remaining = active_requests_.load(std::memory_order_acquire);
        if (remaining > 0) {
            TINYRPC_LOG_WARN("http drain timed out with %u response(s) pending", remaining);
        } else {
            TINYRPC_LOG_INFO("http server drained on port %u", port_);
        }
    }

    bool draining() const noexcept { return draining_.load(std::memory_order_acquire); }

    std::uint32_t active_requests() const noexcept {
        return active_requests_.load(std::memory_order_acquire);
    }

    void note_request_finished() noexcept {
        active_requests_.fetch_sub(1, std::memory_order_acq_rel);
    }

    std::uint16_t port() const noexcept { return port_; }

    std::uint64_t request_count() const noexcept {
        return requests_.load(std::memory_order_relaxed);
    }

    std::uint64_t error_count() const noexcept { return errors_.load(std::memory_order_relaxed); }

    // Open sockets, counted when accepted and dropped the moment one ends, so a peer that has
    // already seen EOF is not still here. Safe to read from any thread.
    std::size_t connection_count() const noexcept {
        return live_connections_.load(std::memory_order_relaxed);
    }

    void set_keep_alive_enabled(bool enabled) noexcept { options_.keep_alive_enabled = enabled; }

    void set_keep_alive_idle_timeout_ms(std::uint32_t timeout_ms) noexcept {
        options_.keep_alive_idle_timeout_ms = timeout_ms;
    }

    void set_max_requests_per_connection(std::size_t max_requests) noexcept {
        options_.max_requests_per_connection = max_requests;
    }

    // Installs the policy that counts connections per peer and requests per connection. A
    // connection keeps the policy it was admitted under, so swapping this while the server runs
    // is safe: the old connections give their quota back to the old policy and new ones start
    // against the new one.
    void set_edge_policy(std::shared_ptr<governance::EdgePolicy> policy) noexcept {
        options_.edge_policy = std::move(policy);
    }

    std::shared_ptr<governance::EdgePolicy> edge_policy() const noexcept {
        return options_.edge_policy;
    }

private:
    friend class HttpConnection;

    class HttpConnection : public EventHandler {
    public:
        HttpConnection(HttpServer& server, std::uint64_t id, std::unique_ptr<Transport> transport,
                       governance::EdgeConnection edge)
            : server_(server), id_(id), transport_(std::move(transport)), edge_(std::move(edge)) {}

        NativeSocket fd() const override {
            return transport_ != nullptr ? transport_->fd() : INVALID_NATIVE_SOCKET;
        }

        // Hands the transport back so a caller that refused the connection can undo its own
        // bookkeeping before anything observes the close.
        std::unique_ptr<Transport> release_transport() noexcept { return std::move(transport_); }

        // The only place a registration is undone, so it is undone once: the timer first (its
        // tick would otherwise look for a connection that is gone), then the descriptor while
        // it is still open, then the transport that owns it.
        void close() noexcept {
            if (closed_) {
                return;
            }
            // The quota comes back first: everything below only unregisters, and a policy that
            // is told about the release after the descriptor is gone would be told about a
            // connection nobody can point at any more.
            edge_.release();
            if (timer_id_ != 0) {
                server_.wheel_.cancel(timer_id_);
                timer_id_ = 0;
            }
            if (transport_ != nullptr && is_valid_native_socket(transport_->fd())) {
                (void)server_.driver_.remove(transport_->fd());
            }
            transport_.reset();
            closed_ = true;
        }

        bool closed() const noexcept { return closed_; }

        // (Re)arms the idle deadline on the server's timing wheel.
        void arm_idle(std::uint32_t timeout_ms) {
            if (timer_id_ != 0) {
                server_.wheel_.cancel(timer_id_);
            }
            timer_id_ =
                server_.wheel_.schedule(timeout_ms, [this] { server_.on_idle_timeout(id_); });
        }

        bool handle_read() override {
            if (closed_) {
                return false;
            }
            // Whether this event opens a transfer or continues one. The answer decides whether the
            // read budget starts a fresh window: the idle wheel is re-armed by every partial
            // request below, so a peer that dribbles a header block one byte every few seconds
            // never reaches its own deadline, and the average over one transfer is the only thing
            // that can tell it apart from a client on a slow link. A buffer that is empty here
            // means the last request was consumed whole, i.e. the peer owes us nothing yet.
            const bool fresh_transfer = incoming_.empty();
            std::uint8_t chunk[4096];
            std::size_t received_total = 0;
            const std::size_t input_cap = server_.options_.limits.max_pending_input_size;
            for (;;) {
                // A record layer reports a still-running handshake the same way, so the
                // reactor keeps asking and no byte is lost while it finishes.
                const IoResult received =
                    server_.driver_.read(*transport_, MutableBufferView(chunk, sizeof(chunk)));
                if (received.ok() && received.bytes > 0) {
                    received_total += static_cast<std::size_t>(received.bytes);
                    incoming_.append(chunk, static_cast<std::size_t>(received.bytes));
                    // One read past the cap is what it takes to know the peer is over it;
                    // reading on would turn the peer's pace into this server's memory.
                    if (incoming_.size() > input_cap) {
                        return reject_overfull_input();
                    }
                    // Decode before asking the socket for more: a body streamed at line rate
                    // is consumed as it arrives instead of being buffered until the socket
                    // runs dry, which is what keeps a large upload from costing the cap.
                    if (!process_incoming()) {
                        return false;
                    }
                    if (out_offset_ < outgoing_.size()) {
                        // An answer is half out; the rest is the write event's business, and
                        // reading on would answer a peer that has not been answered yet.
                        break;
                    }
                    continue;
                }
                if (received.peer_closed()) {
                    finish();
                    return false;
                }
                if (received.interrupted()) {
                    continue;
                }
                if (received.would_block()) {
                    break;
                }
                finish();
                return false;
            }
            if (received_total != 0) {
                const std::uint64_t now = governance::edge_now_ms();
                if (fresh_transfer) {
                    edge_.restart_read_window(now);
                }
                if (edge_.observe_read(received_total, now)) {
                    // 408 rather than a bare close: the request is unfinished, and "you were too
                    // slow" is a status the peer can act on. The same exit the other refusals use.
                    server_.errors_.fetch_add(1, std::memory_order_relaxed);
                    TINYRPC_LOG_WARN("http connection id=%llu closed: edge policy read budget",
                                     static_cast<unsigned long long>(id_));
                    respond_status(codes::REQUEST_TIMEOUT);
                    finish();
                    return false;
                }
            }
            return process_incoming();
        }

        bool handle_write() override {
            if (closed_) {
                return false;
            }
            if (!flush()) {
                finish();
                return false;
            }
            if (out_offset_ < outgoing_.size() || pending_output() > 0) {
                return true;
            }
            complete_response();
            if (!wants_keep_alive_) {
                finish();
                return false;
            }
            reactor_modify_read();
            return process_incoming();
        }

        void handle_error() override {
            if (closed_) {
                return;
            }
            finish();
        }

        // Bytes that arrived before this connection existed, from a listener that read them to
        // learn which protocol the peer speaks. They go through the same path a socket read
        // does, so a request split across the handover is parsed once and in order.
        bool feed(std::string_view bytes) {
            if (closed_) {
                return false;
            }
            if (!bytes.empty()) {
                incoming_.append(bytes.data(), bytes.size());
            }
            return process_incoming();
        }

    private:
        static HttpStatus status_for_error(ErrorCode error) noexcept {
            if (error == ErrorCode::HTTP_METHOD_NOT_ALLOWED) {
                return codes::METHOD_NOT_ALLOWED;
            }
            if (error == ErrorCode::HTTP_BODY_TOO_LARGE) {
                return codes::PAYLOAD_TOO_LARGE;
            }
            // A transfer coding this endpoint does not implement is not a malformed request:
            // the client spoke a legal shape of the protocol that this server cannot decode,
            // which is exactly what 501 says.
            if (error == ErrorCode::HTTP_PROTOCOL_UNSUPPORTED) {
                return codes::NOT_IMPLEMENTED;
            }
            const bool header_overflow = error == ErrorCode::HTTP_HEADER_TOO_LARGE ||
                                         error == ErrorCode::HTTP_TOO_MANY_HEADERS;
            if (header_overflow) {
                return codes::REQUEST_HEADER_FIELDS_TOO_LARGE;
            }
            return codes::BAD_REQUEST;
        }

        // How a body pump step left the connection: the body is whole and the request can be
        // answered, the buffer ran out and the rest is still on the wire, or the connection
        // answered an error and is finished.
        enum class BodyPump { COMPLETE, NEED_MORE, CLOSED };

        // Moves whatever the buffer holds through the seam into the request body. Decoding
        // happens per `next()` call, so a body never has to fit in the read buffer and the
        // bytes of one chunk are copied exactly once.
        BodyPump pump_body() {
            for (;;) {
                const Expected<BodyChunk> chunk = reader_.next(incoming_);
                if (!chunk.has_value()) {
                    if (chunk.error() == ErrorCode::TRUNCATED) {
                        // The cap is reached only by a peer whose framing overhead outruns
                        // what it promises, or by one pushing a body this server will not
                        // hold; either way the answer is about the payload.
                        if (incoming_.size() > server_.options_.limits.max_pending_input_size) {
                            server_.errors_.fetch_add(1, std::memory_order_relaxed);
                            respond_status(codes::PAYLOAD_TOO_LARGE);
                            finish();
                            return BodyPump::CLOSED;
                        }
                        server_.arm_idle_timer(id_);
                        return BodyPump::NEED_MORE;
                    }
                    server_.errors_.fetch_add(1, std::memory_order_relaxed);
                    respond_error(chunk.error());
                    finish();
                    return BodyPump::CLOSED;
                }
                const BodyChunk& piece = chunk.value();
                pending_request_.body.append(piece.data.data(), piece.data.size());
                if (piece.end) {
                    pending_request_.trailers = reader_.trailers();
                    reading_body_ = false;
                    return BodyPump::COMPLETE;
                }
            }
        }

        // A 1xx answer goes out on its own, before the body is read: it tells the client to
        // go ahead. It is not the answer this connection owes, so it touches neither the
        // in-flight count nor the keep-alive decision.
        void write_interim(HttpStatus status) {
            HttpResponse interim;
            interim.status = status;
            outgoing_ = interim.serialize(1, true, false);
            out_offset_ = 0;
            if (!flush()) {
                finish();
                return;
            }
            if (out_offset_ < outgoing_.size()) {
                // A 25-byte interim that the socket would not take is a connection this
                // server cannot answer on; keeping it would mean holding half an interim in
                // front of the real answer.
                finish();
                return;
            }
            outgoing_.clear();
            out_offset_ = 0;
        }

        BodyLimits body_limits() const {
            BodyLimits limits;
            limits.max_body_size = server_.options_.limits.max_body_size;
            return limits;
        }

        bool process_incoming() {
            for (;;) {
                if (closed_) {
                    return false;
                }
                if (!reading_body_) {
                    if (incoming_.empty()) {
                        break;
                    }
                    Expected<HttpHeadOutcome> parsed =
                        parse_http_request_head(incoming_.view(), server_.options_.limits);
                    if (!parsed.has_value()) {
                        if (parsed.error() == ErrorCode::TRUNCATED) {
                            // Partial head: keep the bytes, wait for the remainder.
                            server_.arm_idle_timer(id_);
                            return true;
                        }
                        server_.errors_.fetch_add(1, std::memory_order_relaxed);
                        respond_error(parsed.error());
                        finish();
                        return false;
                    }
                    // Taken by value and moved from, so the head's request is handed to the
                    // connection instead of copied; the scalar members read below survive the
                    // partial move of the request.
                    HttpHeadOutcome head = std::move(parsed.value());
                    incoming_.consume(head.head_bytes);
                    pending_request_ = std::move(head.request);
                    reader_ = BodyReader(head.policy, head.content_length, body_limits());
                    reading_body_ = true;

                    if (head.unsupported_expectation) {
                        // Answered before a body is read, which is the whole point of Expect:
                        // the client does not upload what this server was never going to take.
                        server_.errors_.fetch_add(1, std::memory_order_relaxed);
                        respond_status(codes::EXPECTATION_FAILED);
                        finish();
                        return false;
                    }
                    if (head.policy == FramingPolicy::UPGRADE) {
                        return handover();
                    }
                    if (head.expects_continue && head.policy != FramingPolicy::BODYLESS) {
                        write_interim(codes::CONTINUE);
                        if (closed_) {
                            return false;
                        }
                    }
                }

                const BodyPump pump = pump_body();
                if (pump == BodyPump::CLOSED) {
                    return false;
                }
                if (pump == BodyPump::NEED_MORE) {
                    return true;
                }

                server_.requests_.fetch_add(1, std::memory_order_relaxed);
                ++requests_on_connection_;
                ++pipelined_answered_;
                // The peer is answered as deep as this server will run ahead of it. Beyond
                // that the request is refused as busy rather than queued: a client that
                // pipelines faster than it reads is asking for backpressure, and closing is
                // the only answer available to a server that holds whole requests.
                if (pipelined_answered_ > server_.options_.limits.max_pipelined_requests) {
                    server_.errors_.fetch_add(1, std::memory_order_relaxed);
                    respond_status(codes::SERVICE_UNAVAILABLE);
                    finish();
                    return false;
                }

                // The same answer the pipelining cap gives, one step earlier in the reasoning:
                // a connection asking faster than its share is not handed another answer. 429
                // rather than 503 because the share, not the server, is what ran out, and the
                // connection closes so the peer cannot keep refilling the queue it just lost.
                if (!edge_.admit_request(governance::edge_now_ms())) {
                    server_.errors_.fetch_add(1, std::memory_order_relaxed);
                    TINYRPC_LOG_WARN("http connection id=%llu refused: edge policy request quota",
                                     static_cast<unsigned long long>(id_));
                    respond_status(codes::TOO_MANY_REQUESTS);
                    finish();
                    return false;
                }

                stamp_peer(pending_request_);
                if (!serve(pending_request_)) {
                    return false;
                }
                pending_request_ = HttpRequest{};
                // Reused connection: loop for any pipelined leftover bytes.
            }
            // The burst is answered: the next request starts the depth over, so a long-lived
            // connection is not retired just for having been busy earlier.
            pipelined_answered_ = 0;
            server_.arm_idle_timer(id_);
            return true;
        }

        // Hands the handler the peer it cannot ask the socket for. Asked of the kernel once per
        // connection and remembered: a connection has one peer for its whole life, and asking
        // per request would put a getpeername on the keep-alive path for every request a busy
        // client sends. An answer the kernel refuses is left empty rather than guessed at, which
        // is the same "not known" an empty request field already means.
        void stamp_peer(HttpRequest& request) {
            if (!peer_known_) {
                peer_ = tinyrpc::peer_text(fd());
                peer_known_ = true;
            }
            request.peer = peer_;
        }

        // Answers one parsed request and reports whether the connection stays open. The
        // handler runs behind a catch-all: a handler that throws must not take down the
        // reactor thread and every other connection on it. A throwing handler gets one 500
        // and loses keep-alive, because half of its own state may be gone.
        bool serve(const HttpRequest& request) {
            const bool keep_alive =
                server_.options_.keep_alive_enabled && request.keep_alive() &&
                requests_on_connection_ < server_.options_.max_requests_per_connection;
            if (const StreamHandler* streaming = server_.stream_handler_for(request);
                streaming != nullptr) {
                return serve_stream(request, *streaming, keep_alive);
            }
            // Counted from here until the answer is out, so drain() waits for what the peer
            // is still owed rather than for what a handler happens to be doing.
            server_.active_requests_.fetch_add(1, std::memory_order_acq_rel);
            response_counted_ = true;

            HttpResponse response;
            bool threw = false;
            try {
                response = server_.dispatch(request);
            } catch (const std::exception& error) {
                TINYRPC_LOG_ERROR("http handler threw: %s", error.what());
                threw = true;
            } catch (...) {
                TINYRPC_LOG_ERROR("http handler threw an exception that is not a std::exception");
                threw = true;
            }
            if (threw) {
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                response = server_.reply(codes::INTERNAL_SERVER_ERROR);
            }
            const bool stay_open = keep_alive && !threw;
            // Before the head is serialized, so `Content-Length` and `Content-Encoding`
            // describe the same bytes: a coding chosen any later would have to rewrite a head
            // that is already framed.
            if (response.compressible) {
                response = server_.encode_body(std::move(response), request);
            }
            pending_response_ = true;
            outgoing_ = response.serialize(request.minor_version, stay_open,
                                           request.method != HttpMethod::HEAD);
            out_offset_ = 0;
            wants_keep_alive_ = stay_open;
            return finish_answer(stay_open);
        }

        // The connection's half of a streaming answer. The bytes land in the same outgoing
        // buffer every other answer uses, so one drain path serves both, and the accounting
        // that lets drain() wait is the same.
        class StreamSink final : public HttpStreamSink {
        public:
            explicit StreamSink(HttpConnection& connection) : connection_(connection) {}

            bool append(std::string_view bytes) override {
                if (connection_.closed_) {
                    return false;
                }
                connection_.outgoing_.append(bytes.data(), bytes.size());
                return true;
            }

            bool flush() override { return connection_.closed_ ? false : connection_.flush(); }

            std::size_t backlog() const override {
                return connection_.closed_ ? 0
                                           : connection_.outgoing_.size() - connection_.out_offset_;
            }

            void abandon() override { connection_.finish(); }

        private:
            HttpConnection& connection_;
        };

        // A streaming handler writes the answer itself, so this side owns only the socket and
        // the bookkeeping that decides whether the connection carries another request after
        // it. An answer that began and did not end closes the connection: a chunked body whose
        // terminator never comes leaves the peer waiting, and no later answer can repair it.
        bool serve_stream(const HttpRequest& request, const StreamHandler& handler,
                          bool keep_alive) {
            server_.active_requests_.fetch_add(1, std::memory_order_acq_rel);
            response_counted_ = true;
            pending_response_ = true;
            wants_keep_alive_ = keep_alive;
            outgoing_.clear();
            out_offset_ = 0;

            StreamSink sink(*this);
            HttpStream stream(sink, request.method == HttpMethod::HEAD, request.minor_version,
                              keep_alive, body_limits());
            bool threw = false;
            try {
                (void)handler(request, stream);
            } catch (const std::exception& error) {
                TINYRPC_LOG_ERROR("http streaming handler threw: %s", error.what());
                threw = true;
            } catch (...) {
                TINYRPC_LOG_ERROR(
                    "http streaming handler threw an exception that is not a std::exception");
                threw = true;
            }
            if (threw) {
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
            }
            if (stream.finished()) {
                // Whole, whatever the handler did afterwards.
                return finish_answer(keep_alive);
            }
            if (!stream.started()) {
                // Nothing reached the peer, so the answer can still be an ordinary one. This is
                // also the shape of a handler that threw before writing anything.
                HttpResponse failure = server_.reply(codes::INTERNAL_SERVER_ERROR);
                wants_keep_alive_ = false;
                outgoing_ = failure.serialize(request.minor_version, false);
                out_offset_ = 0;
                return finish_answer(false);
            }
            stream.abandon();
            return false;
        }

        // Pushes what is queued and decides whether this connection carries the next request:
        // drained and keep-alive means yes, anything owed to the peer means the write side
        // finishes the answer first.
        bool finish_answer(bool stay_open) {
            if (!flush()) {
                finish();
                return false;
            }
            if (out_offset_ < outgoing_.size() || pending_output() > 0) {
                reactor_modify_write();
                return true;
            }
            complete_response();
            if (!stay_open) {
                finish();
                return false;
            }
            return true;
        }

        // The peer asked to speak something else after this request. The switch answer goes out
        // while the socket is still ours, because after it the bytes on the wire are no longer
        // HTTP and nothing above may format them; then the transport and whatever was already
        // read go to the handler, which owns both.
        //
        // The connection retires before the handler runs: the descriptor belongs to someone
        // else from that point, and a reactor that delivered one more event to this object
        // would be reading bytes the new owner is about to read.
        bool handover() {
            if (!server_.options_.upgrade) {
                // Nowhere to put it. 501 is the honest answer while the bytes after the head
                // belong to a protocol this server does not speak.
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                respond_status(codes::NOT_IMPLEMENTED);
                finish();
                return false;
            }
            const bool tunnel =
                std::string_view(pending_request_.method.token) == HttpMethod::CONNECT.token;
            // Written by hand rather than through `HttpResponse::serialize`, because a switch
            // answer says `Connection: Upgrade` and the serializer always names what happens
            // after the answer -- which here is not a connection, it is somebody else's.
            const HttpStatus status = tunnel ? codes::OK : codes::SWITCHING_PROTOCOLS;
            std::string answer;
            answer.reserve(96);
            answer += pending_request_.minor_version >= 1 ? "HTTP/1.1 " : "HTTP/1.0 ";
            answer += std::to_string(status.code);
            answer += ' ';
            answer += status.phrase;
            answer += "\r\n";
            if (!tunnel) {
                // A switch names what it switched to; a tunnel answer is bare by definition.
                const std::string* protocol = pending_request_.header("Upgrade");
                if (protocol != nullptr && is_http_field_value(*protocol)) {
                    answer += "Upgrade: ";
                    answer += *protocol;
                    answer += "\r\n";
                }
                answer += "Connection: Upgrade\r\n";
            }
            answer += "\r\n";
            outgoing_ = std::move(answer);
            out_offset_ = 0;
            if (!flush() || out_offset_ < outgoing_.size() || pending_output() > 0) {
                // The peer has to be told it switched before the new owner writes a byte; if
                // that cannot be finished, the connection is not worth handing over.
                finish();
                return false;
            }
            std::unique_ptr<Transport> owned = release_transport();
            if (owned == nullptr) {
                finish();
                return false;
            }
            const int fd = owned->fd();
            if (is_valid_native_socket(fd)) {
                (void)server_.driver_.remove(fd);
            }
            Upgrade offer{pending_request_, std::move(owned),
                          std::string(incoming_.as_string_view())};
            incoming_.clear();
            // `close()` finds no transport from here, so it leaves the descriptor to its new
            // owner and only gives back what this connection had charged.
            server_.retire(id_);
            (void)server_.options_.upgrade(std::move(offer));
            return false;
        }

        void respond_error(ErrorCode error) { respond_status(status_for_error(error)); }

        // One status answered on its own and then closed: the body is the reason phrase, so
        // the peer reads words instead of an empty document.
        void respond_status(HttpStatus status) {
            HttpResponse response;
            response.status = status;
            response.body = std::string(status.phrase);
            outgoing_ = response.serialize(1, false);
            out_offset_ = 0;
            if (!flush()) {
                finish();
            }
        }

        // Refuses what the connection buffered past its cap, then disconnects. A header block
        // that never ended is 431, the code for "your headers are too much"; a peer whose
        // headers are complete is pipelining faster than it is answered, which is 503 -- the
        // size is not the request's fault, the pace is. A body that is still being read is the
        // payload's own answer: 413.
        bool reject_overfull_input() {
            const std::string_view buffered = incoming_.as_string_view();
            const bool headers_complete = buffered.find("\r\n\r\n") != std::string_view::npos;
            server_.errors_.fetch_add(1, std::memory_order_relaxed);
            if (reading_body_) {
                respond_status(codes::PAYLOAD_TOO_LARGE);
                finish();
                return false;
            }
            respond_status(headers_complete ? codes::SERVICE_UNAVAILABLE
                                            : codes::REQUEST_HEADER_FIELDS_TOO_LARGE);
            finish();
            return false;
        }

        bool flush() {
            while (out_offset_ < outgoing_.size()) {
                const IoResult sent = server_.driver_.write(
                    *transport_,
                    BufferView(outgoing_.data() + out_offset_, outgoing_.size() - out_offset_));
                if (sent.ok() && sent.bytes > 0) {
                    out_offset_ += static_cast<std::size_t>(sent.bytes);
                    continue;
                }
                if (sent.interrupted()) {
                    continue;
                }
                if ((sent.ok() && sent.bytes == 0) || sent.would_block()) {
                    return true;
                }
                return false;
            }
            // The caller's bytes are out, but a record layer may still owe ciphertext
            // (half a record the socket could not take). An empty write is what retries
            // it; the descriptor stays write-interested until pending_output() is zero.
            if (pending_output() > 0) {
                (void)server_.driver_.write(*transport_, BufferView{});
            }
            return true;
        }

        std::size_t pending_output() const noexcept {
            return transport_ != nullptr ? transport_->pending_output() : 0;
        }

        void reactor_modify_write() {
            if (!server_.driver_.modify(fd(), EventMask::WRITABLE).has_value()) {
                finish();
            }
        }

        void reactor_modify_read() {
            if (!server_.driver_.modify(fd(), EventMask::READABLE | EventMask::EDGE).has_value()) {
                finish();
            }
        }

        // The one way a connection ends: pay back the answer it owed, then hand it to the
        // server to retire. Retiring here rather than at the next accept is what makes
        // connection_count() drop the moment the peer is gone. Idempotent.
        void finish() noexcept {
            if (closed_) {
                return;
            }
            complete_response();
            server_.retire(id_);
        }

        // Marks the response of the current request as written, so a draining
        // server knows when it can close the connection.
        void complete_response() noexcept {
            if (!pending_response_) {
                return;
            }
            pending_response_ = false;
            if (!response_counted_) {
                return;
            }
            // One answer, one decrement: a path that answered without counting -- a refusal,
            // a parse error -- must not pay back a count it never took.
            response_counted_ = false;
            server_.note_request_finished();
        }

        HttpServer& server_;
        std::uint64_t id_;
        std::unique_ptr<Transport> transport_;
        // The admitted connection this socket was charged as, kept per connection rather than
        // read from the server so that a policy swapped in mid-flight cannot be handed the
        // release of a connection it never admitted. Empty when nothing was charged for it.
        governance::EdgeConnection edge_;
        Buffer incoming_;
        // The request being assembled: head fields once the head is parsed, then the body as
        // the seam hands it over, then the trailers. Kept per connection rather than per call
        // because a body arrives across read events.
        HttpRequest pending_request_;
        BodyReader reader_{FramingPolicy::BODYLESS};
        bool reading_body_ = false;
        std::string outgoing_;
        std::size_t out_offset_ = 0;
        std::size_t requests_on_connection_ = 0;
        // Requests answered since this connection's buffer last ran dry, i.e. how deep the
        // burst is that the peer keeps in flight.
        std::size_t pipelined_answered_ = 0;
        std::uint64_t timer_id_ = 0;
        bool wants_keep_alive_ = false;
        bool closed_ = false;
        bool pending_response_ = false;
        // The peer as text, and whether the kernel has already been asked. Both live here so
        // every request on this connection carries the same answer.
        std::string peer_;
        bool peer_known_ = false;
        // Whether this connection holds an answer counted in the server's in-flight total.
        bool response_counted_ = false;
    };

    // Applies this listener's one content coding to a response whose handler marked it
    // compressible. Three answers, and only the middle one changes a byte: the response as it
    // stands (no coding configured, no coding agreed, or bytes not worth the framing), the
    // encoded body carrying `Content-Encoding` and `Vary`, or a 406 when the caller refused
    // identity and this endpoint has nothing it can produce.
    //
    // A compressor failure is not a fourth answer: the plain body goes out and the failure is
    // logged, because a response that was ready to send should not become a 500 over an
    // encoding nobody required.
    HttpResponse encode_body(HttpResponse response, const HttpRequest& request) const {
        const std::string& encoding = options_.content_coding.encoding;
        if (options_.content_coding.compressor == nullptr || encoding.empty() ||
            !is_http_token(encoding)) {
            return response;
        }
        // A handler that already coded its own bytes, or fixed the length of what it wrote,
        // owns the framing of its answer. Encoding on top would either name the coding twice
        // -- a peer reads that as two layers and undoes both -- or leave a length that
        // describes the bytes before this layer touched them.
        for (const auto& [name, value] : response.headers) {
            if (HttpRequest::equals_ignore_case(name, "content-encoding") ||
                HttpRequest::equals_ignore_case(name, "content-length")) {
                return response;
            }
        }
        const std::string* accept_header = request.header("accept-encoding");
        const internal::AcceptEncoding accept = internal::parse_accept_encoding(
            accept_header == nullptr ? std::string_view{} : std::string_view{*accept_header});
        const std::vector<std::string_view> supported{encoding};
        const internal::CodingDecision decision = internal::choose_content_coding(
            accept, supported, BufferView(std::string_view{response.body}),
            options_.content_coding.min_body_size);

        if (decision.kind == internal::CodingKind::NOT_ACCEPTABLE) {
            HttpResponse refusal = reply(codes::NOT_ACCEPTABLE);
            add_vary(refusal, "Accept-Encoding");
            return refusal;
        }
        if (decision.kind != internal::CodingKind::COMPRESS) {
            return response;
        }

        Buffer packed;
        const Expected<void> encoded = options_.content_coding.compressor->compress(
            BufferView(std::string_view{response.body}), packed);
        if (!encoded.has_value()) {
            TINYRPC_LOG_WARN("http response could not be encoded as %s; sent as identity",
                             encoding.c_str());
            return response;
        }
        // One copy, forced by the response's own shape: `HttpResponse::body` is a string, so
        // the compressed bytes move into it once and every later layer -- `serialize`, the
        // connection's write buffer -- reads them from there without touching them again.
        response.body.assign(reinterpret_cast<const char*>(packed.data()), packed.size());
        response.headers.emplace_back("Content-Encoding", encoding);
        add_vary(response, "Accept-Encoding");
        return response;
    }

    // `Vary` has to name every request header the answer depended on, and an answer may
    // already carry its own list. Appending rather than replacing is what keeps a handler's
    // `Vary: Origin` intact when this layer adds its own, and what keeps a repeated field name
    // from turning into a duplicate entry.
    static void add_vary(HttpResponse& response, std::string_view field) {
        for (auto& [name, value] : response.headers) {
            if (!HttpRequest::equals_ignore_case(name, "vary")) {
                continue;
            }
            std::size_t cursor = 0;
            while (cursor <= value.size()) {
                const std::size_t comma = value.find(',', cursor);
                const std::string_view token = trim(std::string_view{value}.substr(
                    cursor, comma == std::string::npos ? std::string::npos : comma - cursor));
                if (HttpRequest::equals_ignore_case(token, field)) {
                    return;
                }
                if (comma == std::string::npos) {
                    break;
                }
                cursor = comma + 1;
            }
            value.append(", ");
            value.append(field);
            return;
        }
        response.headers.emplace_back("Vary", std::string{field});
    }

    // A status plus its default text: the reason phrase is what a bare 404 or 405 body says,
    // so a call site names the status once and does not repeat the words.
    static HttpResponse reply(HttpStatus status, std::string body = {}) {
        HttpResponse response;
        response.status = status;
        response.body = body.empty() ? std::string(status.phrase) : std::move(body);
        return response;
    }

    // The `Allow` header for one path: the standard tokens in the order a reader expects
    // them, then any extension token this path was given, alphabetically, so the header
    // text is stable enough for a test or a proxy to compare as a string. HEAD follows GET
    // because a GET route answers HEAD, and OPTIONS is always offered once a path exists.
    static std::string allow_text(std::set<std::string> available) {
        if (available.count(std::string(HttpMethod::GET.token)) != 0) {
            available.insert(std::string(HttpMethod::HEAD.token));
        }
        available.insert(std::string(HttpMethod::OPTIONS.token));
        static constexpr std::string_view STANDARD[] = {
            "GET", "HEAD", "POST", "PUT", "PATCH", "DELETE", "OPTIONS", "TRACE", "CONNECT"};
        std::string output;
        for (const std::string_view standard : STANDARD) {
            const auto position = available.find(std::string(standard));
            if (position == available.end()) {
                continue;
            }
            if (!output.empty()) {
                output += ", ";
            }
            output += *position;
            available.erase(position);
        }
        for (const std::string& token : available) {
            if (!output.empty()) {
                output += ", ";
            }
            output += token;
        }
        return output;
    }

    template <typename HandlerType>
    static std::set<std::string> methods_of(const std::map<std::string, HandlerType>& methods) {
        std::set<std::string> tokens;
        for (const auto& entry : methods) {
            tokens.insert(entry.first);
        }
        return tokens;
    }

    // Whether this path already answers this method, by either kind of handler. One entry per
    // pair is the rule for both tables; a second registration would be an overwrite nobody
    // asked for.
    bool serves(const std::string& path, const std::string& token) const {
        if (const auto whole = routes_.find(path);
            whole != routes_.end() && whole->second.find(token) != whole->second.end()) {
            return true;
        }
        const auto streaming = stream_routes_.find(path);
        return streaming != stream_routes_.end() &&
               streaming->second.find(token) != streaming->second.end();
    }

    // The streaming handler this request resolves to, if any. HEAD falls back to the GET
    // stream the way the whole-response table does: same head, no body.
    const StreamHandler* stream_handler_for(const HttpRequest& request) const {
        const auto path_entry = stream_routes_.find(request.path);
        if (path_entry == stream_routes_.end()) {
            return nullptr;
        }
        const std::string token(request.method.token);
        const auto found = path_entry->second.find(token);
        if (found != path_entry->second.end()) {
            return &found->second;
        }
        if (token == HttpMethod::HEAD.token) {
            const auto get_handler = path_entry->second.find(std::string(HttpMethod::GET.token));
            if (get_handler != path_entry->second.end()) {
                return &get_handler->second;
            }
        }
        return nullptr;
    }

    // The methods a path answers at all. A path may own a whole-response handler for some
    // verbs and a streaming one for others, and `Allow` has to name both.
    std::set<std::string> methods_for(const std::string& path) const {
        std::set<std::string> tokens;
        if (const auto whole = routes_.find(path); whole != routes_.end()) {
            tokens = methods_of(whole->second);
        }
        if (const auto streaming = stream_routes_.find(path); streaming != stream_routes_.end()) {
            const std::set<std::string> more = methods_of(streaming->second);
            tokens.insert(more.begin(), more.end());
        }
        return tokens;
    }

    std::set<std::string> every_method() const {
        std::set<std::string> tokens;
        for (const auto& route_entry : routes_) {
            for (const auto& method_entry : route_entry.second) {
                tokens.insert(method_entry.first);
            }
        }
        for (const auto& route_entry : stream_routes_) {
            for (const auto& method_entry : route_entry.second) {
                tokens.insert(method_entry.first);
            }
        }
        return tokens;
    }

    HttpResponse dispatch(const HttpRequest& request) {
        if (draining_.load(std::memory_order_acquire)) {
            return reply(codes::SERVICE_UNAVAILABLE, "Server is shutting down");
        }
        const std::string token(request.method.token);
        const auto route_entry = routes_.find(request.path);
        const auto stream_entry = stream_routes_.find(request.path);
        if (route_entry != routes_.end() || stream_entry != stream_routes_.end()) {
            if (route_entry != routes_.end()) {
                const auto& methods = route_entry->second;
                const auto handler = methods.find(token);
                if (handler != methods.end()) {
                    return handler->second(request);
                }
                // An explicit HEAD route was looked up above and wins; without one, HEAD is the
                // GET answer with the body suppressed, which the serializer already does.
                if (token == HttpMethod::HEAD.token) {
                    const auto get_handler = methods.find(std::string(HttpMethod::GET.token));
                    if (get_handler != methods.end()) {
                        return get_handler->second(request);
                    }
                }
            }
            if (token == HttpMethod::OPTIONS.token) {
                HttpResponse response;
                response.headers.emplace_back("Allow", allow_text(methods_for(request.path)));
                return response;
            }
            HttpResponse response = reply(codes::METHOD_NOT_ALLOWED);
            response.headers.emplace_back("Allow", allow_text(methods_for(request.path)));
            return response;
        }
        // `OPTIONS *` asks the server, not one path, which methods it speaks at all. A route
        // registered on `*` was found above, so an explicit answer still wins.
        if (token == HttpMethod::OPTIONS.token &&
            request.target_form == HttpTargetForm::ASTERISK_FORM) {
            HttpResponse response;
            response.headers.emplace_back("Allow", allow_text(every_method()));
            return response;
        }
        return reply(codes::NOT_FOUND);
    }

    void arm_idle_timer(std::uint64_t id) {
        if (options_.keep_alive_idle_timeout_ms == 0) {
            return;
        }
        const auto iterator = connections_.find(id);
        if (iterator == connections_.end()) {
            return;
        }
        HttpConnection& connection = *iterator->second;
        if (connection.closed()) {
            return;
        }
        connection.arm_idle(options_.keep_alive_idle_timeout_ms);
    }

    void on_idle_timeout(std::uint64_t id) {
        const auto iterator = connections_.find(id);
        if (iterator == connections_.end()) {
            return;
        }
        HttpConnection& connection = *iterator->second;
        if (connection.closed()) {
            retire(id);
            return;
        }
        TINYRPC_LOG_INFO("http connection id=%llu idle timeout after %u ms",
                         static_cast<unsigned long long>(id), options_.keep_alive_idle_timeout_ms);
        // Retiring drops the map entry and unregisters the descriptor before the socket goes,
        // so a peer that observes EOF does not still see the connection in connection_count().
        retire(id);
    }

    bool accept_pending() {
        for (;;) {
            FdGuard accepted;
            const IoResult result = driver_.accept(acceptor_->fd(), accepted);
            if (!result.ok() || !accepted.valid()) {
                if (result.would_block()) {
                    reap_closed();
                    reap_retired();
                    return true;
                }
                if (result.interrupted()) {
                    continue;
                }
                return true;
            }
            if (connections_.size() >= SERVER_MAX_CONNECTION_COUNT) {
                TINYRPC_LOG_WARN("http server connection limit reached");
                continue;
            }
            const std::uint64_t id = next_id_++;
            // Before the transport: a peer over its share is refused while the descriptor is
            // still a plain accepted socket, so no record layer is built for a connection that
            // is not going to be served. `continue` drops the FdGuard, which closes it.
            governance::EdgeConnection edge;
            if (options_.edge_policy != nullptr) {
                const std::string peer = tinyrpc::peer_text(accepted.get());
                edge =
                    governance::admit_edge(options_.edge_policy, peer, governance::edge_now_ms());
                if (!edge.valid()) {
                    TINYRPC_LOG_WARN("http connection from %s refused: edge policy quota",
                                     peer.empty() ? "unknown" : peer.c_str());
                    continue;
                }
            }
            // Asked per connection, not cached: a factory resolved once at start() would never
            // see a reload, and `#151` is the reload. One atomic load plus one reference.
            const auto wired = resolve_tls(options_.tls, custom_layer_, tls::Endpoint::accept());
            if (!wired) {
                // Unreachable through a reload -- neither `enabled` nor `role` may change -- but a
                // listener refusing every peer in silence would be worse than one log line.
                TINYRPC_LOG_ERROR("http connection refused: the [tls] wiring does not resolve");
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
                std::make_unique<HttpConnection>(*this, id, std::move(transport), std::move(edge));
            const auto added = driver_.add(connection->fd(), connection.get(),
                                           EventMask::READABLE | EventMask::EDGE);
            if (!added.has_value()) {
                TINYRPC_LOG_DEBUG("http reactor add failed fd=%d", connection->fd());
                continue;
            }
            TINYRPC_LOG_DEBUG("http accepted fd=%d id=%llu", connection->fd(),
                              static_cast<unsigned long long>(id));
            connections_.emplace(id, std::move(connection));
            live_connections_.fetch_add(1, std::memory_order_relaxed);
            arm_idle_timer(id);
        }
    }

    // Takes a connection out of the live set: the map entry goes now, the descriptor goes
    // through close(), and the object itself waits in `retired_`. Deferred destruction is not
    // politeness -- the usual caller is the connection's own callback, and freeing the object
    // whose handler is on the stack would pull the floor out from under it.
    void retire(std::uint64_t id) {
        const auto iterator = connections_.find(id);
        if (iterator == connections_.end()) {
            return;
        }
        auto owned = std::move(iterator->second);
        connections_.erase(iterator);
        live_connections_.fetch_sub(1, std::memory_order_relaxed);
        owned->close();
        retired_.push_back(std::move(owned));
    }

    // Destroys the connections retirement set aside. Only from a point that no connection
    // callback can be running: the timer tick, an accept, or stop().
    void reap_retired() { retired_.clear(); }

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

    static std::uint64_t steady_now_ms() noexcept {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
    }

    std::uint64_t now_ms() const noexcept { return steady_now_ms(); }

    ::tinyrpc::net::internal::IoDriverHolder driver_holder_;
    IoDriver& driver_;
    std::unique_ptr<Acceptor> acceptor_;
    std::unique_ptr<::tinyrpc::net::internal::PeriodicTimer> clock_;
    TimerWheel wheel_{TIMER_WHEEL_SLOT_COUNT, TIMER_WHEEL_TICK_MS};
    std::uint16_t port_ = 0;
    std::uint64_t next_id_ = 1;
    std::unordered_map<std::uint64_t, std::unique_ptr<HttpConnection>> connections_;
    // Connections taken out of the map whose destructor still has to wait for the callback
    // that retired them to return.
    std::vector<std::unique_ptr<HttpConnection>> retired_;
    // Mirrors connections_.size() for readers outside the reactor thread.
    std::atomic<std::size_t> live_connections_{0};
    // One entry per path, one handler per method token on that path. Two levels rather than
    // one "METHOD path" string because `Allow` has to enumerate the methods of a path, and a
    // flat key would make that a scan of the whole table.
    std::unordered_map<std::string, std::map<std::string, Handler>> routes_;
    std::unordered_map<std::string, std::map<std::string, StreamHandler>> stream_routes_;
    Options options_;
    // Built once in prepare() from `options_.transport_factory`, so the accept path copies a
    // reference instead of allocating a `std::function` per handshake.
    tls::Custom custom_layer_;
    std::atomic<std::uint64_t> requests_{0};
    std::atomic<bool> draining_{false};
    std::atomic<bool> shutdown_started_{false};
    std::atomic<std::uint32_t> active_requests_{0};
    std::atomic<std::uint64_t> errors_{0};
};

}  // namespace tinyrpc::http

#endif  // TINYRPC_HTTP_HTTP_SERVER_HPP
