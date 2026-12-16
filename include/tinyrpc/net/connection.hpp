#ifndef TINYRPC_NET_CONNECTION_HPP
#define TINYRPC_NET_CONNECTION_HPP

#include <sys/socket.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <utility>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/reactor.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc {

// One accepted TCP connection owned by the reactor thread.
//
// The connection keeps an incremental read buffer and a write backlog. Reads are
// drained until EAGAIN, then decoded frame by frame: every complete frame is
// handed to the callback, incomplete tails stay buffered, and any protocol error
// closes the connection instead of desynchronizing the stream. Writes are
// attempted immediately and only ask the reactor for writability when the socket is full.
class Connection : public EventHandler {
public:
    // Returns false to close the connection after the frame is handled.
    using FrameHandler = std::function<bool(Connection&, const codec::Frame&)>;

    // `peer` is the address the accept path read before the socket was wrapped, empty
    // when there is none to read. It is a constructor argument rather than a getpeername()
    // call here because the transport may own the descriptor by now, and because the
    // server reads it on every frame it dispatches.
    Connection(Reactor& reactor, std::unique_ptr<Transport> transport, std::uint64_t id,
               FrameHandler handler, std::string peer = {})
        : reactor_(reactor),
          transport_(std::move(transport)),
          id_(id),
          handler_(std::move(handler)),
          peer_(std::move(peer)),
          last_active_(std::chrono::steady_clock::now()) {}

    // Convenience for callers that have no transport of their own: plain TCP.
    Connection(Reactor& reactor, FdGuard socket, std::uint64_t id, FrameHandler handler,
               std::string peer = {})
        : Connection(reactor, std::make_unique<PlainTransport>(std::move(socket)), id,
                     std::move(handler), std::move(peer)) {}

    ~Connection() override { close(); }

    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    bool handle_read() override {
        if (!request_window_open()) {
            // The window is still full: leave the bytes in the kernel instead of
            // reading work we would only have to queue. finish_request() re-arms
            // the interest, and the hang-up bit keeps a departing peer visible.
            return true;
        }
        for (;;) {
            // Read straight into the buffer tail: recv() fills the storage the
            // decoder will read from, so the bytes cross the kernel boundary
            // once instead of kernel -> stack chunk -> buffer. The buffer
            // decides how much room to hand out, so a peer that sends one
            // small request costs one small chunk rather than a full
            // CONNECTION_READ_BUFFER_SIZE allocation.
            const MutableBufferView room = in_.writable_chunk(CONNECTION_READ_BUFFER_SIZE);
            const std::ptrdiff_t received = transport_->read(room);
            if (received > 0) {
                in_.commit(static_cast<std::size_t>(received));
                last_active_ = std::chrono::steady_clock::now();
                if (in_.size() > RPC_FRAME_MAX_TOTAL_SIZE * 2) {
                    TINYRPC_LOG_WARN("connection id=%llu exceeded the read buffer bound", id_);
                    closed_ = true;
                    return false;
                }
                continue;
            }
            if (received == 0) {
                TINYRPC_LOG_DEBUG("connection id=%llu closed by peer", id_);
                closed_ = true;
                return false;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            TINYRPC_LOG_WARN("connection id=%llu recv failed: errno=%d", id_, errno);
            closed_ = true;
            return false;
        }
        // Decode every complete frame first, then flush once. A handler that
        // answers each frame would otherwise pay one send() syscall per
        // response; batching turns a whole read burst into a single flush.
        return pump_frames();
    }

    // Decodes the frames already buffered and flushes once. Public because a
    // reply that frees an in-flight slot has to trigger it: the bytes it drains
    // were read while the window was full, so no readiness edge is coming.
    bool pump_frames() {
        ++batch_depth_;
        const bool keep = decode_frames();
        --batch_depth_;
        if (keep && batch_depth_ == 0) {
            if (const auto flushed = flush_writes(); !flushed.has_value()) {
                TINYRPC_LOG_WARN("connection id=%llu send failed: errno=%d", id_, errno);
                closed_ = true;
                return false;
            }
        }
        return keep;
    }

    bool handle_write() override {
        const auto flushed = flush_writes();
        if (!flushed.has_value()) {
            TINYRPC_LOG_WARN("connection id=%llu send failed: errno=%d", id_, errno);
            closed_ = true;
            return false;
        }
        return true;
    }

    void handle_error() override {
        TINYRPC_LOG_WARN("connection id=%llu reported reactor error", id_);
        // The reactor keeps reporting the failed descriptor until it is unregistered.
        closed_ = true;
        (void)reactor_.remove(transport_->fd());
    }

    int fd() const override { return transport_->fd(); }

    std::uint64_t id() const noexcept { return id_; }

    // Bytes of a reply being encoded. Owned by the connection so an in-place handler writes
    // into storage that outlives one request: the payload is copied into write_ before
    // send_frame() returns, so the next request may clear and reuse this one. Only touched
    // on the reactor thread that owns the connection.
    Buffer& reply_scratch() noexcept { return reply_scratch_; }

    // The bytes just read, as the decoder sees them. A request can be answered after
    // this function returns, so a payload handed to a worker is pinned out of this
    // buffer (Buffer::pin) instead of copied into a buffer of its own: the share keeps
    // the storage alive across the reads that follow, and the next read that has to
    // compact or grow copies its live region into storage of its own instead of moving
    // bytes a share can see. Only touched on the reactor thread that owns the connection.
    Buffer& read_buffer() noexcept { return in_; }

    bool closed() const noexcept {
        return closed_ || transport_ == nullptr || transport_->fd() < 0;
    }

    std::chrono::steady_clock::time_point last_active() const noexcept { return last_active_; }

    std::uint64_t frames_received() const noexcept { return frames_received_; }

    std::uint64_t frames_sent() const noexcept { return frames_sent_; }

    // Protocol version this peer settled on with a PING, 0 before one arrives. It
    // is a per connection fact because the negotiation frame is answered before any
    // request, and every later frame on this socket has to fit what was agreed. A
    // later PING replaces the value: a peer that renegotiates is taken at its word.
    std::uint16_t negotiated_version() const noexcept { return negotiated_version_; }

    // Optional features the peer advertised in the PING that opened or re-negotiated the
    // connection. Zero until one arrives, which is also the value a peer that predates
    // the feature bits means: it can do none of them. Kept on the connection because it
    // is a property of the pair, not of the frame.
    std::uint32_t peer_features() const noexcept { return peer_features_; }

    void set_peer_features(std::uint32_t features) noexcept { peer_features_ = features; }

    // The peer address from accept(), empty when the kernel had none to give.
    const std::string& peer_address() const noexcept { return peer_; }

    // Reactor thread, set by the PING answer.
    void set_negotiated_version(std::uint16_t version) noexcept { negotiated_version_ = version; }

    // Requests handed to an async handler and not answered yet. The window is
    // per connection so one peer cannot queue unbounded work: when it is full,
    // reading stops and the rest of the burst stays in the read buffer until an
    // answer frees a slot.
    std::size_t outstanding_requests() const noexcept { return outstanding_requests_; }

    bool request_window_open() const noexcept {
        return outstanding_requests_ < SERVER_MAX_INFLIGHT_PER_CONNECTION;
    }

    // Reactor thread, called by the dispatcher right after a frame is handed off.
    void note_request_started() noexcept { ++outstanding_requests_; }

    // Reactor thread, called when an answer closed a slot. Returns true when
    // reading was re-armed, in which case the caller must pump the frames that
    // were already decoded into the read buffer: no readiness edge reports those.
    bool finish_request() noexcept {
        if (outstanding_requests_ == 0) {
            return false;
        }
        --outstanding_requests_;
        if (!read_interest_) {
            if (!set_read_interest(true).has_value()) {
                closed_ = true;
                return false;
            }
            return true;
        }
        return false;
    }

    // Queues one frame and flushes as much as the socket accepts.
    Expected<void> send_frame(const codec::FrameHeader& header, BufferView service_name,
                              BufferView method_name, BufferView payload) {
        if (closed()) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        const std::size_t start = write_.size();
        const auto encoded =
            codec::encode_frame(header, service_name, method_name, payload, write_);
        if (!encoded.has_value()) {
            return encoded.error();
        }
        if (write_.size() > CONNECTION_MAX_WRITE_BACKLOG_SIZE) {
            write_.resize(start);
            TINYRPC_LOG_WARN("connection id=%llu write backlog limit reached (%zu)", id_,
                             CONNECTION_MAX_WRITE_BACKLOG_SIZE);
            return ErrorCode::RESOURCE_EXHAUSTED;
        }
        ++frames_sent_;
        // While a read burst is being decoded, only queue the response; the
        // caller flushes once after the last frame.
        if (batch_depth_ != 0) {
            return make_ok();
        }
        return flush_writes();
    }

    // Queues one frame and writes its body from the caller's storage whenever the socket can
    // take it, which is the normal case: the reply path builds its body in a buffer it already
    // holds, so that buffer goes on the wire next to the queued prefix instead of being copied
    // behind it. A blocked or short write falls back to copying the rest into the backlog, and
    // congestion is the one case where the bytes have to outlive this call.
    Expected<void> send_frame_scattered(const codec::FrameHeader& header, BufferView service_name,
                                        BufferView method_name, BufferView payload) {
        if (closed()) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        const std::size_t start = write_.size();
        const auto encoded =
            codec::encode_frame_prefix(header, service_name, method_name, payload.size(), write_);
        if (!encoded.has_value()) {
            return encoded.error();
        }
        if (write_.size() > CONNECTION_MAX_WRITE_BACKLOG_SIZE) {
            write_.resize(start);
            TINYRPC_LOG_WARN("connection id=%llu write backlog limit reached (%zu)", id_,
                             CONNECTION_MAX_WRITE_BACKLOG_SIZE);
            return ErrorCode::RESOURCE_EXHAUSTED;
        }
        ++frames_sent_;
        // Something is already owed, or a read burst is being decoded: the frame has to wait
        // behind it, and waiting means its body has to be copied.
        if (batch_depth_ != 0 || start != 0) {
            const Expected<void> queued = append_to_backlog(payload);
            if (!queued.has_value()) {
                write_.resize(start);
                return queued.error();
            }
            if (batch_depth_ != 0) {
                return make_ok();
            }
            return flush_writes();
        }
        const std::size_t prefix = write_.size();
        const std::array<BufferView, 2> parts{write_.view(), payload};
        const std::ptrdiff_t accepted = transport_->write_scatter(parts.data(), parts.size());
        if (accepted < 0 && errno != EINTR) {
            return ErrorCode::SOCKET_ERROR;
        }
        if (accepted < 0) {
            // Interrupted before a byte moved: the frame waits like any other backlog.
            const Expected<void> queued = append_to_backlog(payload);
            if (!queued.has_value()) {
                write_.resize(start);
                return queued.error();
            }
            return flush_writes();
        }
        if (accepted == 0) {
            // The socket cannot take more right now, so the frame waits behind its prefix.
            const Expected<void> queued = append_to_backlog(payload);
            if (!queued.has_value()) {
                write_.resize(start);
                return queued.error();
            }
            return set_write_interest(true);
        }
        const std::size_t moved = static_cast<std::size_t>(accepted);
        const std::size_t prefix_sent = moved < prefix ? moved : prefix;
        write_.consume(prefix_sent);
        // Only the tail the socket could not take is copied; the common case copies nothing.
        const std::size_t body_sent = moved - prefix_sent;
        if (body_sent < payload.size()) {
            const Expected<void> queued = append_to_backlog(payload.drop(body_sent));
            if (!queued.has_value()) {
                return queued.error();
            }
        }
        return flush_writes();
    }

    // Appends bytes that have to outlive the call to the backlog, refusing rather than
    // growing past this connection's limit.
    Expected<void> append_to_backlog(BufferView bytes) {
        if (write_.size() + bytes.size() > CONNECTION_MAX_WRITE_BACKLOG_SIZE) {
            TINYRPC_LOG_WARN("connection id=%llu write backlog limit reached (%zu)", id_,
                             CONNECTION_MAX_WRITE_BACKLOG_SIZE);
            return ErrorCode::RESOURCE_EXHAUSTED;
        }
        write_.append(bytes);
        return make_ok();
    }

    // Queues raw bytes, used for management traffic that is not framed.
    Expected<void> send_bytes(BufferView data) {
        if (closed()) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        const std::size_t start = write_.size();
        write_.append(data);
        if (write_.size() > CONNECTION_MAX_WRITE_BACKLOG_SIZE) {
            write_.resize(start);
            return ErrorCode::RESOURCE_EXHAUSTED;
        }
        if (batch_depth_ != 0) {
            return make_ok();
        }
        return flush_writes();
    }

    // Idempotent close; unregisters the descriptor before releasing it. The
    // transport owns the descriptor, so dropping it closes the socket.
    void close() noexcept {
        if (closed_) {
            return;
        }
        closed_ = true;
        if (transport_ != nullptr && transport_->fd() >= 0) {
            (void)reactor_.remove(transport_->fd());
        }
        transport_.reset();
        in_.clear();
        write_.clear();
    }

private:
    bool decode_frames() {
        for (;;) {
            if (in_.size() < RPC_FRAME_HEADER_SIZE) {
                return true;
            }
            const auto header = codec::decode_frame_header(in_.view());
            if (!header.has_value()) {
                TINYRPC_LOG_WARN("connection id=%llu sent a malformed frame header: %s", id_,
                                 std::string(tinyrpc::to_string(header.error())).c_str());
                closed_ = true;
                return false;
            }
            if (header->frame_size > RPC_FRAME_MAX_TOTAL_SIZE) {
                TINYRPC_LOG_WARN("connection id=%llu announced oversized frame %u", id_,
                                 header->frame_size);
                closed_ = true;
                return false;
            }
            if (in_.size() < header->frame_size) {
                return true;
            }

            const Expected<codec::Frame> frame = codec::decode_frame(*header, in_.view());
            if (!frame) {
                TINYRPC_LOG_WARN("connection id=%llu sent a malformed frame: %s", id_,
                                 std::string(tinyrpc::to_string(frame.error())).c_str());
                closed_ = true;
                return false;
            }

            const bool keep = handler_ ? handler_(*this, frame.value()) : true;
            in_.consume(frame.value().header.frame_size);
            ++frames_received_;
            if (!keep) {
                closed_ = true;
                return false;
            }
            // The in-flight window is full: stop here and stop watching the
            // socket, so the peer is pushed back by TCP instead of filling our
            // queue. finish_request() re-arms reading and drains the rest.
            if (!request_window_open()) {
                if (!set_read_interest(false).has_value()) {
                    closed_ = true;
                    return false;
                }
                return true;
            }
        }
    }

    Expected<void> flush_writes() {
        while (!write_.empty()) {
            const std::ptrdiff_t sent = transport_->write(write_.view());
            if (sent > 0) {
                write_.consume(static_cast<std::size_t>(sent));
                continue;
            }
            if (sent < 0 && errno == EINTR) {
                continue;
            }
            // A transport reports "cannot take more right now" as 0. Plain TCP
            // reaches it through a full socket buffer, a record layer through a
            // half written record, so both wait for the same writability event.
            if (sent == 0 || (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) {
                return set_write_interest(true);
            }
            return ErrorCode::SOCKET_ERROR;
        }
        // The backlog is empty, but a buffering transport may still owe bytes. write(empty)
        // is the seam's way of saying "flush what you already hold", and skipping it would
        // spin: the reactor would arm write interest, the socket is writable immediately,
        // and the write event would fire again without a byte of the held record moving.
        if (transport_->pending_output() != 0) {
            const std::ptrdiff_t flushed = transport_->write(BufferView{});
            if (flushed < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                return ErrorCode::SOCKET_ERROR;
            }
            if (transport_->pending_output() != 0) {
                // Still owed: the socket is full, and the next write event retries it.
                return set_write_interest(true);
            }
        }
        return set_write_interest(false);
    }

    Expected<void> set_write_interest(bool enable) {
        if (enable == write_interest_) {
            return make_ok();
        }
        const bool previous = write_interest_;
        write_interest_ = enable;
        const Expected<void> updated = update_interest();
        if (!updated.has_value()) {
            write_interest_ = previous;
            return updated.error();
        }
        return make_ok();
    }

    Expected<void> set_read_interest(bool enable) {
        if (enable == read_interest_) {
            return make_ok();
        }
        const bool previous = read_interest_;
        read_interest_ = enable;
        const Expected<void> updated = update_interest();
        if (!updated.has_value()) {
            read_interest_ = previous;
            return updated.error();
        }
        return make_ok();
    }

    // Recomputes the interest from both flags. Edge triggered, like the
    // registration: re-arming through modify() also re-arms edge detection, so
    // data that arrived while reading was suspended is reported again.
    Expected<void> update_interest() {
        EventMask events = EventMask::EDGE;
        if (read_interest_) {
            events = events | EventMask::READABLE;
        } else {
            // Suspended, but a peer that goes away must still be noticed:
            // the hang-up bit alone would keep an aborted connection until the
            // idle timeout reaps it.
            events = events | EventMask::HANGUP;
        }
        if (write_interest_) {
            events = events | EventMask::WRITABLE;
        }
        return reactor_.modify(transport_->fd(), events);
    }

    Reactor& reactor_;
    std::unique_ptr<Transport> transport_;
    std::uint64_t id_ = 0;
    FrameHandler handler_;
    std::string peer_;
    // Bytes of a reply being encoded, reused across requests on this connection.
    Buffer in_;
    Buffer write_;
    Buffer reply_scratch_;
    bool write_interest_ = false;
    bool read_interest_ = true;
    bool closed_ = false;
    std::size_t outstanding_requests_ = 0;
    // Non-zero while handle_read() is decoding a burst; send_frame() then
    // queues instead of flushing so the burst costs one send, not N.
    std::uint32_t batch_depth_ = 0;
    std::chrono::steady_clock::time_point last_active_;
    std::uint64_t frames_received_ = 0;
    std::uint64_t frames_sent_ = 0;
    std::uint16_t negotiated_version_ = 0;
    // The peer address from accept(), empty when the kernel had none to give.
    // Feature bits of the peer, from its last accepted PING.
    std::uint32_t peer_features_ = 0;
};

}  // namespace tinyrpc

#endif  // TINYRPC_NET_CONNECTION_HPP
