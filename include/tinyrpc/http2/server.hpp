#ifndef TINYRPC_HTTP2_SERVER_HPP
#define TINYRPC_HTTP2_SERVER_HPP

#include <sys/timerfd.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>  // IWYU pragma: keep
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/frame.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/hpack.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/epoll_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc::http2 {

// A gRPC endpoint over HTTP/2, so that grpcurl, Envoy and every cross-language client can
// call into a tinyrpc service.
//
// The connection side is h2c: the client preface followed by frames, with our SETTINGS
// sent as soon as the socket is accepted. Behind TLS the same code works on a port that
// only speaks HTTP/2 -- the preface decides what the peer wants -- but ALPN is not
// negotiated here, so a port that mixes HTTP/1 and HTTP/2 is not a configuration this
// server claims to handle.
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
class Http2Server {
public:
    using Handler = std::function<GrpcReply(const GrpcRequest&)>;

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
    };

    explicit Http2Server(EpollReactor& reactor) : Http2Server(reactor, Options{}) {}

    Http2Server(EpollReactor& reactor, Options options)
        : reactor_(reactor), options_(std::move(options)) {}

    ~Http2Server() { stop(); }

    Http2Server(const Http2Server&) = delete;
    Http2Server& operator=(const Http2Server&) = delete;

    // Exact match on the raw `:path`, which for a gRPC method is `/package.Service/Method`.
    void route(std::string path, Handler handler) {
        routes_.insert_or_assign(std::move(path), std::move(handler));
    }

    Expected<void> start(std::string_view ip, std::uint16_t port) {
        auto listener = create_tcp_listener(ip, port);
        if (!listener.has_value()) {
            return listener.error();
        }
        const auto bound = bound_port(listener->get());
        if (!bound.has_value()) {
            return bound.error();
        }
        acceptor_ =
            std::make_unique<Acceptor>(std::move(*listener), [this] { return accept_pending(); });
        const auto added =
            reactor_.add(acceptor_->fd(), acceptor_.get(), EpollReactor::READ_EVENTS | EPOLLET);
        if (!added.has_value()) {
            acceptor_.reset();
            return added.error();
        }
        port_ = bound.value();

        if (options_.idle_timeout_ms > 0) {
            clock_ = std::make_unique<PeriodicTimer>(reactor_, TIMER_WHEEL_TICK_MS,
                                                     [this] { on_tick(); });
            if (!clock_->valid()) {
                (void)reactor_.remove(acceptor_->fd());
                acceptor_.reset();
                clock_.reset();
                port_ = 0;
                return ErrorCode::SOCKET_ERROR;
            }
            const auto clock_added =
                reactor_.add(clock_->fd(), clock_.get(), EpollReactor::READ_EVENTS | EPOLLET);
            if (!clock_added.has_value()) {
                (void)reactor_.remove(acceptor_->fd());
                acceptor_.reset();
                clock_.reset();
                port_ = 0;
                return clock_added.error();
            }
        }
        TINYRPC_LOG_INFO("http2 server listening on %s:%u", std::string(ip).c_str(), port_);
        return make_ok();
    }

    // Reactor thread only, or after the loop has stopped: it unregisters descriptors.
    void stop() {
        if (acceptor_ != nullptr) {
            (void)reactor_.remove(acceptor_->fd());
            acceptor_.reset();
        }
        if (clock_ != nullptr) {
            (void)reactor_.remove(clock_->fd());
            clock_.reset();
        }
        for (auto& entry : connections_) {
            (void)reactor_.remove(entry.second->fd());
            entry.second->close();
        }
        connections_.clear();
        live_connections_.store(0, std::memory_order_relaxed);
        port_ = 0;
    }

    std::uint16_t port() const noexcept { return port_; }

    std::uint64_t request_count() const noexcept {
        return requests_.load(std::memory_order_relaxed);
    }

    std::uint64_t error_count() const noexcept { return errors_.load(std::memory_order_relaxed); }

    std::size_t connection_count() const noexcept {
        return live_connections_.load(std::memory_order_relaxed);
    }

    std::size_t route_count() const noexcept { return routes_.size(); }

private:
    // A timerfd as an event handler: the reactor's only source of time, since everything
    // else here is edge triggered and would never wake up on its own.
    class PeriodicTimer : public EventHandler {
    public:
        PeriodicTimer(EpollReactor& reactor, std::uint32_t interval_ms,
                      std::function<void()> on_tick)
            : reactor_(reactor), on_tick_(std::move(on_tick)) {
            fd_.reset(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC));
            if (!fd_.valid()) {
                return;
            }
            itimerspec spec{};
            spec.it_interval.tv_sec = interval_ms / 1000U;
            spec.it_interval.tv_nsec = static_cast<long>(interval_ms % 1000U) * 1000000L;
            spec.it_value = spec.it_interval;
            if (::timerfd_settime(fd_.get(), 0, &spec, nullptr) < 0) {
                fd_.reset();
            }
        }

        ~PeriodicTimer() override {
            if (fd_.valid()) {
                (void)reactor_.remove(fd_.get());
            }
        }

        PeriodicTimer(const PeriodicTimer&) = delete;
        PeriodicTimer& operator=(const PeriodicTimer&) = delete;

        bool valid() const noexcept { return fd_.valid(); }

        bool handle_read() override {
            std::uint64_t expirations = 0;
            const ssize_t ignored = ::read(fd_.get(), &expirations, sizeof(expirations));
            (void)ignored;
            if (on_tick_) {
                on_tick_();
            }
            return true;
        }

        bool handle_write() override { return true; }
        void handle_error() override { (void)reactor_.remove(fd_.get()); }
        int fd() const override { return fd_.get(); }

    private:
        EpollReactor& reactor_;
        FdGuard fd_;
        std::function<void()> on_tick_;
    };

    static std::uint64_t steady_now_ms() noexcept {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
    }

    // One tick of the idle clock. A sweep rather than a timer per connection: an HTTP/2
    // connection is long lived and there are few of them, so comparing one timestamp each
    // costs less than the bookkeeping a pending timer per connection would need.
    void on_tick() {
        if (options_.idle_timeout_ms == 0) {
            return;
        }
        const std::uint64_t now = steady_now_ms();
        std::vector<std::uint64_t> expired;
        for (const auto& entry : connections_) {
            if (entry.second->closed()) {
                continue;
            }
            if (now - entry.second->last_activity_ms() >= options_.idle_timeout_ms) {
                expired.push_back(entry.first);
            }
        }
        for (const std::uint64_t id : expired) {
            on_idle_timeout(id);
        }
    }

    void on_idle_timeout(std::uint64_t id) {
        const auto iterator = connections_.find(id);
        if (iterator == connections_.end()) {
            return;
        }
        if (iterator->second->closed()) {
            connections_.erase(iterator);
            live_connections_.fetch_sub(1, std::memory_order_relaxed);
            return;
        }
        TINYRPC_LOG_INFO("http2 connection id=%llu idle timeout after %u ms",
                         static_cast<unsigned long long>(id), options_.idle_timeout_ms);
        // Dropped from the map before the socket closes, so a peer that observes EOF does not
        // still see the connection in connection_count().
        auto owned = std::move(iterator->second);
        connections_.erase(iterator);
        live_connections_.fetch_sub(1, std::memory_order_relaxed);
        (void)reactor_.remove(owned->fd());
        owned->close();
    }

    class Acceptor : public EventHandler {
    public:
        Acceptor(FdGuard fd, std::function<bool()> on_accept)
            : fd_(std::move(fd)), on_accept_(std::move(on_accept)) {}

        bool handle_read() override { return on_accept_(); }
        bool handle_write() override { return true; }
        void handle_error() override {}
        int fd() const override { return fd_.get(); }

    private:
        FdGuard fd_;
        std::function<bool()> on_accept_;
    };

    // Per-stream state. A unary call needs little: what the request named, the body as it
    // arrives, and whatever part of the reply the peer's window has not let out yet.
    struct Stream {
        std::string path;
        std::string body;
        std::string pending;
        std::vector<std::pair<std::string, std::string>> trailers;
        std::int64_t send_window = kDefaultInitialWindowSize;
        bool headers_done = false;
        bool remote_closed = false;
        bool trailers_sent = false;
    };

    class H2Connection : public EventHandler {
    public:
        H2Connection(Http2Server& server, std::uint64_t id, std::unique_ptr<Transport> transport)
            : server_(server), id_(id), transport_(std::move(transport)) {
            TINYRPC_LOG_DEBUG("http2 connection id=%llu accepted",
                              static_cast<unsigned long long>(id_));
            // Sent before the preface arrives: a server may, and it saves a round trip.
            outgoing_ = make_server_settings_frame();
            last_activity_ms_ = steady_now_ms();
        }

        std::uint64_t last_activity_ms() const noexcept { return last_activity_ms_; }

        int fd() const override { return transport_ != nullptr ? transport_->fd() : -1; }

        void close() noexcept {
            transport_.reset();
            closed_ = true;
        }

        bool closed() const noexcept { return closed_; }

        bool handle_read() override {
            if (transport_ == nullptr) {
                return false;
            }
            std::uint8_t chunk[4096];
            for (;;) {
                const std::ptrdiff_t received =
                    transport_->read(MutableBufferView(chunk, sizeof(chunk)));
                if (received > 0) {
                    last_activity_ms_ = steady_now_ms();
                    incoming_.append(chunk, static_cast<std::size_t>(received));
                    continue;
                }
                if (received == 0) {
                    close();
                    return false;
                }
                if (errno == EINTR) {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                }
                close();
                return false;
            }
            if (!process_frames()) {
                return false;
            }
            if (!flush()) {
                close();
                return false;
            }
            if (out_offset_ < outgoing_.size()) {
                reactor_modify_write();
            }
            return true;
        }

        bool handle_write() override {
            if (!flush()) {
                close();
                return false;
            }
            if (out_offset_ < outgoing_.size()) {
                return true;
            }
            reactor_modify_read();
            return true;
        }

        void handle_error() override { close(); }

        // Writes what the constructor queued -- our SETTINGS -- without waiting for the peer
        // to speak first, so a client that reads before it writes is not left waiting.
        bool flush_pending() {
            if (!flush()) {
                close();
                return false;
            }
            if (out_offset_ < outgoing_.size()) {
                reactor_modify_write();
            }
            return true;
        }

    private:
        bool flush() {
            if (transport_ == nullptr) {
                return false;
            }
            while (out_offset_ < outgoing_.size()) {
                const std::ptrdiff_t sent = transport_->write(
                    BufferView(outgoing_.data() + out_offset_, outgoing_.size() - out_offset_));
                if (sent > 0) {
                    last_activity_ms_ = steady_now_ms();
                    out_offset_ += static_cast<std::size_t>(sent);
                    continue;
                }
                if (sent < 0 && errno == EINTR) {
                    continue;
                }
                if (sent == 0 || (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) {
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

        void reactor_modify_write() {
            if (!server_.reactor_.modify(fd(), EpollReactor::WRITE_EVENTS).has_value()) {
                close();
            }
        }

        void reactor_modify_read() {
            if (!server_.reactor_.modify(fd(), EpollReactor::READ_EVENTS | EPOLLET).has_value()) {
                close();
            }
        }

        // GOAWAY then close: the peer learns why instead of seeing a bare EOF.
        bool fail_connection(FrameError error, std::string_view debug) {
            server_.errors_.fetch_add(1, std::memory_order_relaxed);
            outgoing_ += make_goaway(last_peer_stream_, error, debug);
            (void)flush();
            close();
            return false;
        }

        bool process_frames() {
            for (;;) {
                if (!preface_done_) {
                    const std::size_t needed = kClientPreface.size() - preface_matched_;
                    const BufferView pending = incoming_.view();
                    const std::size_t take = std::min(pending.size(), needed);
                    if (take > 0) {
                        if (std::memcmp(pending.data(), kClientPreface.data() + preface_matched_,
                                        take) != 0) {
                            return fail_connection(FrameError::Protocol, "bad client preface");
                        }
                        preface_matched_ += take;
                        incoming_.consume(take);
                    }
                    if (preface_matched_ < kClientPreface.size()) {
                        return true;
                    }
                    preface_done_ = true;
                    continue;
                }
                const BufferView pending = incoming_.view();
                if (pending.size() < kFrameHeaderSize) {
                    return true;
                }
                const auto parsed = parse_frame_header(pending);
                if (!parsed.has_value()) {
                    return fail_connection(FrameError::Protocol, "unreadable frame header");
                }
                const FrameHeader frame = parsed.value();
                if (frame.length > kDefaultMaxFrameSize) {
                    return fail_connection(FrameError::FrameSize,
                                           "frame larger than SETTINGS allows");
                }
                if (pending.size() < kFrameHeaderSize + frame.length) {
                    return true;
                }
                const BufferView payload = pending.subview(kFrameHeaderSize, frame.length);
                // Handle before consuming: the payload is a view into the buffer, and
                // consume() reclaims the storage when the frame is the whole of it.
                const bool keep = handle_frame(frame, payload);
                incoming_.consume(kFrameHeaderSize + frame.length);
                if (!keep) {
                    return false;
                }
            }
        }

        bool handle_frame(const FrameHeader& frame, BufferView payload) {
            switch (frame.type) {
                case FrameType::Data:
                    return handle_data(frame, payload);
                case FrameType::Headers:
                    return handle_headers(frame, payload);
                case FrameType::Continuation:
                    return handle_continuation(frame, payload);
                case FrameType::Settings:
                    return handle_settings(frame, payload);
                case FrameType::Ping:
                    return handle_ping(frame, payload);
                case FrameType::WindowUpdate:
                    return handle_window_update(frame, payload);
                case FrameType::RstStream:
                    return handle_rst_stream(frame, payload);
                case FrameType::GoAway:
                    // The peer is leaving; nothing this connection sends can be wanted.
                    close();
                    return false;
                case FrameType::PushPromise:
                    // Only clients receive pushes. A client that sends one is confused
                    // about which end of the connection it is.
                    return fail_connection(FrameError::Protocol, "PUSH_PROMISE from a client");
                case FrameType::Priority:
                    return true;
            }
            // A type this endpoint does not implement is ignored, as the protocol asks.
            return true;
        }

        bool handle_settings(const FrameHeader& frame, BufferView payload) {
            if (frame.stream_id != 0) {
                return fail_connection(FrameError::Protocol, "SETTINGS on a stream");
            }
            if (has_flag(frame, kFlagAck)) {
                if (!payload.empty()) {
                    return fail_connection(FrameError::Protocol, "SETTINGS ack with a payload");
                }
                return true;
            }
            const std::uint32_t previous = peer_.initial_window_size;
            const auto applied = apply_settings(payload, peer_);
            if (!applied.has_value()) {
                return fail_connection(FrameError::Protocol, "invalid SETTINGS");
            }
            if (peer_.initial_window_size != previous) {
                // RFC 9113 section 6.9.2: the change applies to every open stream.
                const auto delta = static_cast<std::int64_t>(peer_.initial_window_size) -
                                   static_cast<std::int64_t>(previous);
                for (auto& entry : streams_) {
                    entry.second.send_window += delta;
                }
            }
            // The peer's HEADER_TABLE_SIZE bounds the encoder, and this encoder keeps no
            // dynamic table, so there is nothing to apply. What bounds the decoder is the
            // value this endpoint advertised, and a size update inside a header block can
            // only go down from there.
            outgoing_ += make_settings_ack();
            return true;
        }

        bool handle_ping(const FrameHeader& frame, BufferView payload) {
            if (payload.size() != 8) {
                return fail_connection(FrameError::FrameSize, "PING without eight bytes");
            }
            if (has_flag(frame, kFlagAck)) {
                return true;
            }
            std::array<std::uint8_t, 8> echoed{};
            std::memcpy(echoed.data(), payload.data(), echoed.size());
            outgoing_ += make_ping(true, echoed);
            return true;
        }

        bool handle_window_update(const FrameHeader& frame, BufferView payload) {
            const auto increment = parse_window_update(payload);
            if (!increment.has_value()) {
                return fail_connection(FrameError::Protocol, "invalid WINDOW_UPDATE");
            }
            const std::int64_t delta = increment.value();
            if (frame.stream_id == 0) {
                connection_window_ += delta;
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
                found->second.send_window += delta;
                flush_stream(found->first, found->second);
            }
            // A window update for a stream we already finished is harmless and ignored.
            return true;
        }

        bool handle_rst_stream(const FrameHeader& frame, BufferView payload) {
            const auto error = parse_rst_stream(payload);
            if (!error.has_value()) {
                return fail_connection(FrameError::Protocol, "RST_STREAM with a bad payload");
            }
            server_.errors_.fetch_add(1, std::memory_order_relaxed);
            streams_.erase(frame.stream_id);
            return true;
        }

        bool handle_headers(const FrameHeader& frame, BufferView payload) {
            if (frame.stream_id == 0) {
                return fail_connection(FrameError::Protocol, "HEADERS on stream 0");
            }
            if (header_block_open_) {
                return fail_connection(FrameError::Protocol, "HEADERS inside a header block");
            }
            const auto fragment = header_fragment(frame, payload);
            if (!fragment.has_value()) {
                return fail_connection(FrameError::Protocol, "malformed HEADERS");
            }
            header_block_open_ = true;
            header_block_stream_ = frame.stream_id;
            header_block_end_stream_ = has_flag(frame, kFlagEndStream);
            header_block_.assign(fragment.value().bytes.as_string_view());
            continuations_ = 0;
            if (!has_flag(frame, kFlagEndHeaders)) {
                return true;
            }
            return finish_header_block();
        }

        bool handle_continuation(const FrameHeader& frame, BufferView payload) {
            if (!header_block_open_ || frame.stream_id != header_block_stream_) {
                return fail_connection(FrameError::Protocol, "stray CONTINUATION");
            }
            if (++continuations_ > HTTP2_MAX_CONTINUATION_COUNT) {
                return fail_connection(FrameError::EnhanceYourCalm, "header block too fragmented");
            }
            const auto fragment = header_fragment(frame, payload);
            if (!fragment.has_value()) {
                return fail_connection(FrameError::Protocol, "malformed CONTINUATION");
            }
            header_block_.append(fragment.value().bytes.as_string_view());
            if (header_block_.size() > kMaxHeaderBlockBytes) {
                return fail_connection(FrameError::EnhanceYourCalm, "header block too large");
            }
            if (!has_flag(frame, kFlagEndHeaders)) {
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
                return fail_connection(FrameError::Compression, "HPACK block could not be decoded");
            }
            if (streams_.size() >= server_.options_.max_concurrent_streams) {
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                streams_.erase(stream_id);
                outgoing_ += make_rst_stream(stream_id, FrameError::RefusedStream);
                return true;
            }
            std::string path;
            std::string method;
            std::string content_type;
            for (const HeaderField& field : decoded.value()) {
                if (field.name == ":path") {
                    path = field.value;
                } else if (field.name == ":method") {
                    method = field.value;
                } else if (field.name == "content-type") {
                    content_type = field.value;
                }
            }
            Stream& stream = streams_[stream_id];
            stream.path = std::move(path);
            stream.headers_done = true;
            stream.remote_closed = end_stream;
            stream.send_window = peer_.initial_window_size;
            last_peer_stream_ = std::max(last_peer_stream_, stream_id);

            if (method != "POST") {
                write_trailers_only(stream_id, GrpcStatus::Unimplemented,
                                    "gRPC methods answer POST");
                return true;
            }
            if (content_type.rfind(kGrpcContentType, 0) != 0) {
                write_http_error(stream_id, 415);
                return true;
            }
            if (stream.remote_closed) {
                dispatch(stream_id);
            }
            return true;
        }

        bool handle_data(const FrameHeader& frame, BufferView payload) {
            if (frame.stream_id == 0) {
                return fail_connection(FrameError::Protocol, "DATA on stream 0");
            }
            const auto found = streams_.find(frame.stream_id);
            if (found == streams_.end()) {
                // A frame for a stream we closed: the peer will learn from our RST_STREAM.
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            Stream& stream = found->second;
            if (!stream.headers_done) {
                return fail_connection(FrameError::Protocol, "DATA before HEADERS");
            }
            if (stream.body.size() + payload.size() > HTTP2_MAX_STREAM_BODY_SIZE) {
                server_.errors_.fetch_add(1, std::memory_order_relaxed);
                outgoing_ += make_rst_stream(frame.stream_id, FrameError::EnhanceYourCalm);
                streams_.erase(found);
                return true;
            }
            stream.body.append(payload.as_string_view());
            // Return the window we just consumed on both levels, so a peer can send a body
            // larger than the 64 KiB it starts with.
            if (!payload.empty()) {
                outgoing_ +=
                    make_window_update(frame.stream_id, static_cast<std::uint32_t>(payload.size()));
                outgoing_ += make_window_update(0, static_cast<std::uint32_t>(payload.size()));
            }
            if (has_flag(frame, kFlagEndStream)) {
                stream.remote_closed = true;
                dispatch(frame.stream_id);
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
            server_.requests_.fetch_add(1, std::memory_order_relaxed);
            const auto prefix = parse_grpc_prefix(BufferView(found->second.body));
            if (!prefix.has_value()) {
                write_trailers_only(stream_id, grpc_status_from_error(prefix.error()),
                                    to_string(prefix.error()));
                return;
            }
            if (found->second.body.size() < kGrpcPrefixSize + prefix.value().length) {
                write_trailers_only(stream_id, GrpcStatus::InvalidArgument,
                                    "message shorter than its prefix claims");
                return;
            }
            const auto handler = server_.routes_.find(found->second.path);
            if (handler == server_.routes_.end()) {
                write_trailers_only(stream_id, GrpcStatus::Unimplemented,
                                    std::string("no handler for ") + found->second.path);
                return;
            }
            GrpcRequest request;
            request.path = found->second.path;
            request.message = found->second.body.substr(kGrpcPrefixSize, prefix.value().length);
            const GrpcReply reply = handler->second(request);
            write_reply(stream_id, reply);
        }

        void write_reply(std::uint32_t stream_id, const GrpcReply& reply) {
            if (reply.status != GrpcStatus::Ok && reply.message.empty()) {
                write_trailers_only(stream_id, reply.status, reply.status_message);
                return;
            }
            std::vector<std::pair<std::string, std::string>> headers{
                {":status", "200"},
                {"content-type", std::string(kGrpcContentType)},
                {"grpc-encoding", "identity"},
            };
            for (const auto& entry : reply.metadata) {
                headers.push_back(entry);
            }
            const std::string block = encoder_.encode(headers);
            append_frame(outgoing_, FrameType::Headers, kFlagEndHeaders, stream_id, block);

            const auto found = streams_.find(stream_id);
            if (found == streams_.end()) {
                return;
            }
            Stream& stream = found->second;
            stream.pending = encode_grpc_message(BufferView(reply.message));
            stream.trailers = grpc_trailers(reply.status, reply.status_message);
            flush_stream(stream_id, stream);
        }

        void write_trailers_only(std::uint32_t stream_id, GrpcStatus status,
                                 std::string_view message) {
            std::vector<std::pair<std::string, std::string>> headers{
                {":status", "200"},
                {"content-type", std::string(kGrpcContentType)},
            };
            for (auto& trailer : grpc_trailers(status, message)) {
                headers.push_back(std::move(trailer));
            }
            const std::string block = encoder_.encode(headers);
            append_frame(outgoing_, FrameType::Headers, kFlagEndHeaders | kFlagEndStream, stream_id,
                         block);
            streams_.erase(stream_id);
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
            append_frame(outgoing_, FrameType::Headers, kFlagEndHeaders | kFlagEndStream, stream_id,
                         block);
            streams_.erase(stream_id);
        }

        // Sends as much of a stream's pending DATA as both windows allow, then the trailers
        // once it is all out. Called when a reply is produced and again on every
        // WINDOW_UPDATE that could unblock it.
        void flush_stream(std::uint32_t stream_id, Stream& stream) {
            while (!stream.pending.empty()) {
                const auto frame_limit = static_cast<std::int64_t>(peer_.max_frame_size);
                const auto pending = static_cast<std::int64_t>(stream.pending.size());
                const std::int64_t allowed =
                    std::min({stream.send_window, connection_window_, frame_limit, pending});
                if (allowed <= 0) {
                    return;
                }
                const auto length = static_cast<std::size_t>(allowed);
                append_frame(outgoing_, FrameType::Data, 0, stream_id,
                             std::string_view(stream.pending.data(), length));
                stream.pending.erase(0, length);
                stream.send_window -= allowed;
                connection_window_ -= allowed;
            }
            if (stream.trailers_sent) {
                return;
            }
            stream.trailers_sent = true;
            const std::string block = encoder_.encode(stream.trailers);
            append_frame(outgoing_, FrameType::Headers, kFlagEndHeaders | kFlagEndStream, stream_id,
                         block);
            streams_.erase(stream_id);
        }

        static constexpr std::size_t kMaxHeaderBlockBytes = HTTP2_MAX_HEADER_LIST_SIZE * 4U;

        Http2Server& server_;
        std::uint64_t id_;
        std::unique_ptr<Transport> transport_;
        Buffer incoming_;
        std::string outgoing_;
        std::size_t out_offset_ = 0;
        std::size_t preface_matched_ = 0;
        std::size_t continuations_ = 0;
        std::uint32_t last_peer_stream_ = 0;
        std::uint64_t last_activity_ms_ = 0;
        std::int64_t connection_window_ = kDefaultInitialWindowSize;
        PeerSettings peer_;
        HpackDecoder decoder_;
        HpackEncoder encoder_;
        std::unordered_map<std::uint32_t, Stream> streams_;
        std::string header_block_;
        std::uint32_t header_block_stream_ = 0;
        bool header_block_end_stream_ = false;
        bool header_block_open_ = false;
        bool preface_done_ = false;
        bool closed_ = false;
    };

    bool accept_pending() {
        for (;;) {
            auto accepted = accept_connection(acceptor_->fd());
            if (!accepted.has_value()) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    reap_closed();
                    return true;
                }
                if (errno == EINTR) {
                    continue;
                }
                return true;
            }
            if (connections_.size() >= SERVER_MAX_CONNECTION_COUNT) {
                TINYRPC_LOG_WARN("http2 server connection limit reached");
                continue;
            }
            const std::uint64_t id = next_id_++;
            std::unique_ptr<Transport> transport;
            if (options_.transport_factory) {
                transport = options_.transport_factory(std::move(*accepted));
            } else {
                transport = std::make_unique<PlainTransport>(std::move(*accepted));
            }
            if (transport == nullptr) {
                continue;
            }
            auto connection = std::make_unique<H2Connection>(*this, id, std::move(transport));
            H2Connection* raw = connection.get();
            const auto added = reactor_.add(raw->fd(), raw, EpollReactor::READ_EVENTS | EPOLLET);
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

    EpollReactor& reactor_;
    std::unique_ptr<Acceptor> acceptor_;
    std::unique_ptr<PeriodicTimer> clock_;
    std::uint16_t port_ = 0;
    std::uint64_t next_id_ = 1;
    std::unordered_map<std::uint64_t, std::unique_ptr<H2Connection>> connections_;
    std::unordered_map<std::string, Handler> routes_;
    Options options_;
    std::atomic<std::size_t> live_connections_{0};
    std::atomic<std::uint64_t> requests_{0};
    std::atomic<std::uint64_t> errors_{0};
};

}  // namespace tinyrpc::http2

#endif  // TINYRPC_HTTP2_SERVER_HPP