#ifndef TINYRPC_RPC_RPC_CHANNEL_HPP
#define TINYRPC_RPC_RPC_CHANNEL_HPP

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
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc {
class Transport;
}

namespace tinyrpc::codec {
class Compressor;
}

namespace tinyrpc::trace {
class Exporter;
class Sampler;
}  // namespace tinyrpc::trace

namespace tinyrpc::rpc {

namespace detail {
class RpcChannelCore;
}

// What one attempt can say about itself when it comes back failed, for a caller that has to
// decide whether repeating it is safe. `frame_written` turns true once the whole frame was handed
// to the connection -- queued for the socket, not necessarily out of it: before that the peer
// cannot have run anything, and after it the caller has to assume it might have. While an
// attempt is still travelling it is told the cautious value (true), and the exact one is
// written when the attempt ends. A frame that never left the channel leaves it false.
//
// `server_hint_ms` is the other half: a peer that refused on capacity knows when the capacity
// comes back, and says so in the reply's metadata. Zero means the answer carried no opinion,
// which is what every answer but a refusal carries. An asynchronous call learns it when the
// future is collected, so a report handed to one has to outlive that collection.
struct AttemptReport {
    bool frame_written = false;
    std::uint32_t server_hint_ms = 0;
};

// Unary client channel over one TCP connection.
//
// Calls share the connection rather than taking turns on it: each registers its request id,
// writes its frame under the send lock and waits for the slot that carries its own id back,
// so a slow call does not hold a fast one behind it and the peer may answer in any order.
// A connection holds up to CLIENT_MAX_INFLIGHT_PER_CONNECTION calls at a time.
//
// The implementation is hidden behind a pimpl; the public header only needs the frame,
// error, buffer and interceptor declarations.
class RpcChannel {
public:
    using Clock = std::chrono::steady_clock;

    explicit RpcChannel(std::string host, std::uint16_t port,
                        std::uint32_t timeout_ms = CLIENT_DEFAULT_REQUEST_TIMEOUT_MS);

    RpcChannel(const RpcChannel&) = delete;
    RpcChannel& operator=(const RpcChannel&) = delete;

    ~RpcChannel();

    Expected<Buffer> call(std::string_view service, std::string_view method, BufferView request,
                          std::uint32_t timeout_ms = 0);

    // The same call, started from metadata the caller owns. The channel fills in the fields it
    // owns -- the deadline it derives from `timeout_ms` and the trace it was given -- and takes
    // the rest from `carry`, which today means the idempotency key a server dedups on. Narrow on
    // purpose: a caller that could set the deadline here would be able to tell the peer it has
    // more time than it does.
    Expected<Buffer> call(std::string_view service, std::string_view method, BufferView request,
                          std::uint32_t timeout_ms, const codec::FrameMetadata& carry,
                          AttemptReport* report = nullptr);

    // Issues a unary call without waiting for its answer: the frame is handed to the channel's
    // loop when this returns, which writes it as soon as the connection is up, and the future
    // becomes ready once that loop has read the answer into the call's slot. No dial, handshake
    // or read happens on the calling thread, so an unreachable peer costs this thread nothing
    // but the frame it built. A future that is destroyed without being collected gives its call
    // up: a frame that never reached the wire is simply not written, and one that did is
    // cancelled to the peer.
    //
    // The future may outlive this object. It holds the channel's state weakly, so
    // destroying the channel fails the calls still in flight and collecting their futures
    // afterwards returns `CONNECTION_CLOSED` rather than reading a connection that has
    // been torn down. An answer already read into the call before the channel went away
    // is still delivered, and the completion hooks of an admission link run once either
    // way.
    //
    // The interceptor chain runs for admission only, on the same terms the server uses for a
    // handler that answers later: a link sees the request, may refuse it, and may register a
    // completion hook, which runs exactly once when the call ends.
    std::future<Expected<Buffer>> call_async(std::string_view service, std::string_view method,
                                             BufferView request, std::uint32_t timeout_ms = 0);

    // The async twin of the carry overload above: the links see the metadata the caller brought
    // before the frame is built from it. The report says whether this attempt put its frame on
    // the wire, which is what decides if a caller may repeat it; it is filled before the future
    // is returned, because the submit happens on this thread even though the wait does not.
    std::future<Expected<Buffer>> call_async(std::string_view service, std::string_view method,
                                             BufferView request, std::uint32_t timeout_ms,
                                             const codec::FrameMetadata& carry,
                                             AttemptReport* report = nullptr);

    // Span pipeline of this channel. The exporter is the switch.
    void set_trace_pipeline(std::shared_ptr<trace::Sampler> sampler,
                            std::shared_ptr<trace::Exporter> exporter) noexcept;

    bool tracing() const noexcept;

    // Tears the connection down. Safe to call from any thread.
    void close() noexcept;

    // Trace context attached to every request this channel sends.
    void set_trace_context(codec::TraceId trace_id, std::uint64_t span_id) noexcept;

    void clear_trace_context() noexcept;

    // Adopts the trace context of the request being served.
    void set_trace_context(const codec::FrameMetadata& metadata) noexcept;

    // Installs the byte stream a call crosses.
    void set_transport_factory(std::function<std::unique_ptr<Transport>(FdGuard)> factory);

    // Installs the assembly this channel dials with: the same entry point the servers use, asked
    // per connect so a reload reaches the next connection. Setting it together with a factory is
    // refused when the connection is attempted, and an open connection is dropped, since a stream
    // built for another configuration cannot be reused.
    void set_tls(tinyrpc::tls::Assembly assembly);

    bool connected() const noexcept;

    // Calls this channel is waiting on. A connection is shared between callers, so how much
    // room it has left is what a pool needs in order to decide between reusing it and opening
    // another one.
    std::size_t inflight_count() const noexcept;

    // Whether the peer closed its side of a socket that is not carrying a call. This is the one
    // thing a channel cannot learn from its own bookkeeping: nothing here fails until something
    // is written into the closed socket, and by then the caller has spent a round trip on it. A
    // pool asks before it lends a parked channel; a channel that never dialled, or whose socket
    // has bytes waiting, answers false, because only an end of file proves the peer gone.
    bool peer_closed() noexcept;

    // Version agreed on the current connection; empty before negotiation and after close().
    std::optional<std::uint16_t> negotiated_version() const noexcept;

    const std::string& host() const noexcept;

    std::uint16_t port() const noexcept;

    // Links that see every call before its frame is written.
    void set_interceptors(InterceptorChain chain);

    std::shared_ptr<const InterceptorChain> interceptors() const;

    // Payload compression for this channel.
    void set_compressor(std::shared_ptr<const codec::Compressor> compressor) noexcept;

    bool compression_active() const noexcept;

    // One open stream, as the caller sees it. A stream borrows its channel.
    class Stream {
    public:
        Stream(Stream&& other) noexcept;

        Stream& operator=(Stream&& other) noexcept;

        Stream(const Stream&) = delete;
        Stream& operator=(const Stream&) = delete;

        ~Stream();

        Expected<void> send(BufferView payload);

        Expected<void> finish();

        Expected<bool> recv(Buffer& out);

        void cancel();

        std::uint64_t request_id() const noexcept;

        std::optional<ErrorCode> failure() const;

        bool input_closed() const;

    private:
        friend class RpcChannel;
        friend class detail::RpcChannelCore;

        struct State;

        Stream(detail::RpcChannelCore* channel, std::shared_ptr<State> state);

        Expected<void> push(codec::MessageType type, BufferView payload);

        detail::RpcChannelCore* channel_ = nullptr;
        std::shared_ptr<State> state_;
    };

    // Opens a stream. `first`, when it carries bytes, rides along with the START frame.
    Expected<Stream> open_stream(std::string_view service, std::string_view method,
                                 BufferView first = BufferView{}, std::uint32_t timeout_ms = 0);

private:
    // Shared rather than unique: a future returned by `call_async` may be collected
    // after this object is gone, and a late collector needs something that outlives the
    // wait to notice that. It is held weakly by the future, so the connection still dies
    // with the channel -- what outlives it is the state a late collector reads, not the
    // socket.
    std::shared_ptr<detail::RpcChannelCore> core_;
};

}  // namespace tinyrpc::rpc

#if defined(TINYRPC_HEADER_ONLY)
#include "tinyrpc/detail/rpc_channel_impl.hpp"
#endif

#endif  // TINYRPC_RPC_RPC_CHANNEL_HPP