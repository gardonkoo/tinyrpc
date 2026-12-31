// Implementation of RpcServer and its nested request/stream handles.
//
// The public header declares the surface and owns a pointer to RpcServerCore;
// everything that needs the connection, metrics, tracing and compression types
// lives here, compiled once by src/rpc/rpc_server.cpp for the archive build and
// inlined by every consumer when TINYRPC_HEADER_ONLY is set.
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/compress/internal/estimator.hpp"
#include "tinyrpc/concurrency/thread_pool.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/detail/core_inline.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/idl/message_stream.hpp"
#include "tinyrpc/log/interval_log_gate.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/metrics/exemplar.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/acceptor.hpp"
#include "tinyrpc/net/connection.hpp"
#include "tinyrpc/net/connection_manager.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/internal/accept_dispatcher.hpp"
#include "tinyrpc/net/listener.hpp"
#include "tinyrpc/net/reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/tls/resolve.hpp"
#include "tinyrpc/rpc/edge_admission.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/trace/exporter.hpp"
#include "tinyrpc/trace/sampler.hpp"
#include "tinyrpc/trace/span.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

// The body is compiled once by the archive unit and inlined in header-only mode;
// the macro is what makes the same text legal in both modes.
// NOLINTBEGIN(misc-definitions-in-headers)
namespace tinyrpc::rpc {

// A frame a handler thread posted to the reactor, once the manager has tried to write it. The
// manager ends a connection whose write path broke, so there is nothing to retry here; what is
// left is saying so, at a level that does not turn a peer that hung up mid stream into one log
// line per message it already sent.
TINYRPC_CORE_INLINE void report_posted_frame(const Expected<void>& sent,
                                             std::uint64_t connection_id,
                                             std::uint64_t request_id) {
    if (sent.has_value()) {
        return;
    }
    if (sent.error() == ErrorCode::CONNECTION_CLOSED || sent.error() == ErrorCode::NOT_FOUND) {
        TINYRPC_LOG_DEBUG("connection id=%llu request id=%llu frame dropped: the peer is gone",
                          connection_id, request_id);
        return;
    }
    TINYRPC_LOG_WARN("connection id=%llu request id=%llu frame dropped: %s", connection_id,
                     request_id, std::string(tinyrpc::to_string(sent.error())).c_str());
}

struct RpcServer::RequestContext::State {
    std::function<void(Expected<Buffer>&&)> complete;
    // Settles a call that was retired before its handler answered: cancels the
    // deadline timer, runs the completion hooks and records the outcome once.
    // The bool defers the connection-window release to a posted reactor task,
    // which is required when the retirement happens inside the decode loop.
    std::function<void(ErrorCode, bool)> finish_retired;
    // Claims the reply-once gate if still open, then runs finish_retired with the
    // given outcome. Reactor thread only.
    std::function<void(ErrorCode)> retire;
    std::string service;
    std::string method;
    std::uint64_t request_id = 0;
    codec::FrameMetadata metadata;
    // Invoked once by the reply-once gate with the final call outcome.
    std::vector<CompletionHook> completion_hooks;
    std::atomic<bool> replied{false};
    // Set by a cancel frame on the reactor thread and read by the handler on a
    // worker thread, which is the only pair that can race here.
    std::atomic<bool> cancelled{false};
    // Connection metadata captured at dispatch so a retire path can cancel the
    // timer and release the window slot without the original frame.
    std::shared_ptr<std::uint64_t> deadline_timer;
    std::weak_ptr<ConnectionManager> manager;
    Reactor* reactor = nullptr;
    std::uint64_t connection_id = 0;
};
struct RpcServer::ServerStream::State {
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<Buffer> incoming;
    std::string service;
    std::string method;
    std::string trace_fields;
    // The stream a transport handed over, when this one did not arrive on a connection this
    // server accepted: an HTTP/2 gRPC stream, or anything else speaking idl::MessageStream.
    // When it is set, recv/send/end route through it and the connection fields below stay
    // unused -- there is no connection, no request id and no window to keep.
    std::shared_ptr<idl::MessageStream> transport;
    std::uint64_t request_id = 0;
    std::uint64_t connection_id = 0;
    std::weak_ptr<ConnectionManager> manager;
    Reactor* reactor = nullptr;
    std::size_t bytes_in = 0;
    std::size_t bytes_out = 0;
    // Credit based window, agreed when the stream started. `flow_controlled` is
    // false for a peer that never advertised the feature: that peer keeps the
    // queue limit as its only backpressure, which is what it can read.
    bool flow_controlled = false;
    // How many bytes this side may still write without hearing from the peer. The
    // window size is the "nothing in flight" state, which is what lets one message
    // larger than the whole window through without splitting it.
    std::size_t credit_out = RPC_STREAM_WINDOW_BYTES;
    // Bytes this side has read and not yet credited back to the peer.
    std::size_t consumed_in = 0;
    // Peer feature bits and the compressor, captured when the stream started: both
    // are properties of the connection and stay put for its lifetime.
    std::uint32_t peer_features = 0;
    std::shared_ptr<const codec::Compressor> compressor;
    // Stream sends that waited for credit, published as one counter.
    std::atomic<std::uint64_t>* window_stalls = nullptr;
    // The peer said END: no more messages will arrive, but the stream lives on
    // until the handler has answered everything it already read.
    bool input_closed = false;
    // The END frame left here. One per stream, whichever side ends it.
    bool finished = false;
    // Why reading stopped, OK while the stream is still healthy. A cancel, a
    // deadline and a limit breach all land here, so recv() never has to guess.
    ErrorCode failure = ErrorCode::OK;
    // Who the chain decided the caller is, and the scope it needed. Copied out of
    // the chain's attributes when the stream was admitted, because the audit line
    // written when it ends runs long after that context is gone.
    std::string caller;
    std::string scope;
    // Invoked once when the stream reaches its terminal state.
    std::vector<CompletionHook> completion_hooks;
    // Id of the deadline timer guarding this stream, 0 once it fired or was
    // cancelled. Shared, so whichever exit runs last can cancel it on the reactor
    // that armed it.
    std::shared_ptr<std::uint64_t> deadline_timer;
    // Wired by the server when the stream is admitted. Settles the timer, the hooks,
    // the metrics, the audit line and the registry entry exactly once, whichever exit
    // runs first: the handler's END, a cancel, a deadline, a close or a shutdown.
    std::function<void(ErrorCode)> settle;
    // Cleared by the settlement. Guarded by mutex.
    bool settled = false;
    // Messages each way, counted here rather than at the metrics call so a stream
    // that ends while its handler is parked still reports what it carried.
    std::size_t messages_in = 0;
    std::size_t messages_out = 0;
    std::chrono::steady_clock::time_point started{};
};

TINYRPC_CORE_INLINE RpcServer::RequestContext::RequestContext(RequestContext&& other) noexcept =
    default;
TINYRPC_CORE_INLINE RpcServer::RequestContext& RpcServer::RequestContext::operator=(
    RequestContext&& other) noexcept = default;
TINYRPC_CORE_INLINE const std::string& RpcServer::RequestContext::service() const noexcept {
    return state_->service;
}
TINYRPC_CORE_INLINE const std::string& RpcServer::RequestContext::method() const noexcept {
    return state_->method;
}
TINYRPC_CORE_INLINE std::uint64_t RpcServer::RequestContext::request_id() const noexcept {
    return state_->request_id;
}
TINYRPC_CORE_INLINE const codec::FrameMetadata& RpcServer::RequestContext::metadata()
    const noexcept {
    return state_->metadata;
}
TINYRPC_CORE_INLINE void RpcServer::RequestContext::reply(Expected<Buffer> response) const {
    if (state_ == nullptr || state_->replied.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    // The wheel tick is coarser than a short deadline, so the timer cannot be the only
    // place that enforces one: a handler that answers after the deadline has passed is as
    // late as one that never answers, and the caller is entitled to DEADLINE_EXCEEDED
    // either way. Checked on the wall clock the deadline on the wire is expressed in.
    const auto& deadline = state_->metadata.deadline_unix_ms;
    const auto wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::system_clock::now().time_since_epoch())
                             .count();
    if (response.has_value() && deadline.has_value() &&
        wall_ms >= static_cast<std::int64_t>(*deadline)) {
        run_completion_hooks(std::move(state_->completion_hooks),
                             Expected<Buffer>(ErrorCode::DEADLINE_EXCEEDED));
        state_->complete(Expected<Buffer>(ErrorCode::DEADLINE_EXCEEDED));
        return;
    }
    run_completion_hooks(std::move(state_->completion_hooks), response);
    state_->complete(std::move(response));
}
TINYRPC_CORE_INLINE bool RpcServer::RequestContext::cancelled() const noexcept {
    return state_ != nullptr && state_->cancelled.load(std::memory_order_acquire);
}
TINYRPC_CORE_INLINE RpcServer::RequestContext::RequestContext(std::shared_ptr<State> state)
    : state_(std::move(state)) {}

TINYRPC_CORE_INLINE Expected<bool> RpcServer::ServerStream::recv(Buffer& out) {
    if (state_->transport != nullptr) {
        std::shared_ptr<idl::MessageStream> transport;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (state_->failure != ErrorCode::OK) {
                return state_->failure;
            }
            transport = state_->transport;
        }
        const Expected<bool> received = transport->recv(out);
        if (received.has_value() && received.value()) {
            std::lock_guard<std::mutex> lock(state_->mutex);
            state_->bytes_in += out.size();
            ++state_->messages_in;
        }
        return received;
    }
    std::shared_ptr<ConnectionManager> manager;
    Reactor* reactor = nullptr;
    std::uint64_t connection_id = 0;
    std::uint64_t request_id = 0;
    std::uint32_t credit = 0;
    std::unique_lock<std::mutex> lock(state_->mutex);
    if (state_->settled) {
        return ErrorCode::RPC_CANCELLED;
    }
    state_->ready.wait(lock, [this]() {
        return !state_->incoming.empty() || state_->input_closed ||
               state_->failure != ErrorCode::OK;
    });
    if (state_->settled) {
        return ErrorCode::RPC_CANCELLED;
    }
    if (!state_->incoming.empty()) {
        out = std::move(state_->incoming.front());
        state_->incoming.pop_front();
        // Credit is granted for what was actually read, in half-window batches: a
        // frame per message would be one write per read for no benefit.
        if (state_->flow_controlled) {
            state_->consumed_in += out.size();
            if (state_->consumed_in >= RPC_STREAM_WINDOW_BYTES / 2) {
                credit = static_cast<std::uint32_t>(state_->consumed_in);
                state_->consumed_in = 0;
                manager = state_->manager.lock();
                reactor = state_->reactor;
                connection_id = state_->connection_id;
                request_id = state_->request_id;
            }
        }
        lock.unlock();
        if (credit != 0 && manager != nullptr && reactor != nullptr) {
            reactor->post([manager = std::move(manager), connection_id, request_id, credit]() {
                codec::FrameHeader header;
                header.type = codec::MessageType::STREAM_WINDOW_UPDATE;
                header.request_id = request_id;
                std::uint8_t bytes[RPC_STREAM_WINDOW_UPDATE_PAYLOAD_SIZE];
                codec::encode_window_update(credit, bytes);
                const Expected<void> sent =
                    manager->send_response(connection_id, header, BufferView{}, BufferView{},
                                           BufferView(bytes, sizeof(bytes)));
                report_posted_frame(sent, connection_id, request_id);
            });
        }
        return true;
    }
    if (state_->input_closed) {
        return false;
    }
    return state_->failure;
}
TINYRPC_CORE_INLINE Expected<void> RpcServer::ServerStream::send(BufferView payload) {
    if (payload.size() > RPC_FRAME_MAX_PAYLOAD_SIZE) {
        return ErrorCode::LIMIT_EXCEEDED;
    }
    if (state_->transport != nullptr) {
        std::shared_ptr<idl::MessageStream> transport;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (state_->failure != ErrorCode::OK) {
                return state_->failure;
            }
            if (state_->finished) {
                return ErrorCode::INVALID_ARGUMENT;
            }
            if (state_->bytes_out + payload.size() > RPC_STREAM_MAX_TOTAL_BYTES) {
                return ErrorCode::RESOURCE_EXHAUSTED;
            }
            state_->bytes_out += payload.size();
            ++state_->messages_out;
            transport = state_->transport;
        }
        return transport->send(payload);
    }
    codec::FrameHeader header;
    header.type = codec::MessageType::STREAM_MESSAGE;
    std::shared_ptr<ConnectionManager> manager;
    std::shared_ptr<const codec::Compressor> compressor;
    std::uint32_t peer_features = 0;
    Reactor* reactor = nullptr;
    std::uint64_t connection_id = 0;
    {
        std::unique_lock<std::mutex> lock(state_->mutex);
        if (state_->settled) {
            return ErrorCode::RPC_CANCELLED;
        }
        if (state_->failure != ErrorCode::OK) {
            return state_->failure;
        }
        if (state_->finished) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (state_->bytes_out + payload.size() > RPC_STREAM_MAX_TOTAL_BYTES) {
            return ErrorCode::RESOURCE_EXHAUSTED;
        }
        // Wait for credit rather than overrun a reader that is not keeping up. A
        // message larger than the whole window is admitted once the window is
        // back to full, which means nothing is in flight and no message has to be
        // split across sends.
        while (state_->flow_controlled && payload.size() > state_->credit_out &&
               state_->credit_out != RPC_STREAM_WINDOW_BYTES) {
            if (state_->window_stalls != nullptr) {
                state_->window_stalls->fetch_add(1, std::memory_order_relaxed);
            }
            state_->ready.wait(lock);
            if (state_->failure != ErrorCode::OK) {
                return state_->failure;
            }
            if (state_->finished) {
                return ErrorCode::INVALID_ARGUMENT;
            }
        }
        if (state_->flow_controlled) {
            state_->credit_out =
                payload.size() >= state_->credit_out ? 0 : state_->credit_out - payload.size();
        }
        state_->bytes_out += payload.size();
        ++state_->messages_out;
        manager = state_->manager.lock();
        compressor = state_->compressor;
        peer_features = state_->peer_features;
        reactor = state_->reactor;
        connection_id = state_->connection_id;
        header.request_id = state_->request_id;
    }
    if (manager == nullptr || reactor == nullptr) {
        return ErrorCode::CONNECTION_CLOSED;
    }
    // Compressed on the worker thread, before the post: the reactor only has to
    // write what it is handed. The credit charged above counted the plain bytes,
    // which is the unit the peer credits back, so squeezing them here only changes
    // how they travel. A block that did not shrink is sent as it is, because the
    // flag's whole point is fewer bytes on the wire.
    Buffer squeezed;
    BufferView wire = payload;
    if (compressor != nullptr && ::tinyrpc::compress::internal::worth_compressing(payload) &&
        (peer_features & compressor->feature()) != 0U && compressor->compress(payload, squeezed) &&
        squeezed.size() < payload.size()) {
        wire = squeezed.view();
        header.flags |= static_cast<std::uint8_t>(codec::FrameFlags::COMPRESSED);
    }
    // The socket belongs to the reactor that owns it, so a write from a worker is a
    // post: the copy of the payload here is the price of not making the connection
    // map thread safe for one caller.
    reactor->post([manager = std::move(manager), connection_id, header, payload = Buffer(wire)]() {
        const Expected<void> sent = manager->send_response(connection_id, header, BufferView{},
                                                           BufferView{}, payload.view());
        if (!sent) {
            TINYRPC_LOG_DEBUG("stream id=%llu message dropped: %s", header.request_id,
                              std::string(tinyrpc::to_string(sent.error())).c_str());
        }
    });
    return make_ok();
}
TINYRPC_CORE_INLINE Expected<void> RpcServer::ServerStream::finish() {
    return end(ErrorCode::OK);
}
TINYRPC_CORE_INLINE Expected<void> RpcServer::ServerStream::fail(ErrorCode error) {
    return end(error);
}
TINYRPC_CORE_INLINE bool RpcServer::ServerStream::cancelled() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->failure == ErrorCode::RPC_CANCELLED;
}
TINYRPC_CORE_INLINE const std::string& RpcServer::ServerStream::service() const noexcept {
    return state_->service;
}
TINYRPC_CORE_INLINE const std::string& RpcServer::ServerStream::method() const noexcept {
    return state_->method;
}
TINYRPC_CORE_INLINE std::uint64_t RpcServer::ServerStream::request_id() const noexcept {
    return state_->request_id;
}
TINYRPC_CORE_INLINE RpcServer::ServerStream::ServerStream(std::shared_ptr<State> state)
    : state_(std::move(state)) {}
TINYRPC_CORE_INLINE Expected<void> RpcServer::ServerStream::end(ErrorCode error) {
    if (state_->transport != nullptr) {
        std::shared_ptr<idl::MessageStream> transport;
        std::function<void(ErrorCode)> settle;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (state_->settled) {
                return ErrorCode::RPC_CANCELLED;
            }
            if (state_->finished) {
                return make_ok();
            }
            state_->finished = true;
            state_->failure = error;
            settle = state_->settle;
            transport = state_->transport;
        }
        if (error == ErrorCode::OK) {
            (void)transport->finish();
        } else {
            (void)transport->fail(error);
        }
        if (settle) {
            settle(error);
        }
        return make_ok();
    }
    codec::FrameHeader header;
    header.type = codec::MessageType::STREAM_END;
    header.status = codec::to_rpc_status(error);
    std::shared_ptr<ConnectionManager> manager;
    Reactor* reactor = nullptr;
    std::uint64_t connection_id = 0;
    std::function<void(ErrorCode)> settle;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->settled) {
            return ErrorCode::RPC_CANCELLED;
        }
        if (state_->finished) {
            return make_ok();
        }
        state_->finished = true;
        state_->failure = error;
        settle = state_->settle;
        manager = state_->manager.lock();
        reactor = state_->reactor;
        connection_id = state_->connection_id;
        header.request_id = state_->request_id;
    }
    state_->ready.notify_all();
    // Settled here rather than in the handler task: a stream is over the moment its
    // END is decided, so a handler that lingers must not keep the deadline timer,
    // the metrics and the registry entry alive behind it.
    if (settle) {
        settle(error);
    }
    if (manager == nullptr || reactor == nullptr) {
        return ErrorCode::CONNECTION_CLOSED;
    }
    reactor->post([manager = std::move(manager), connection_id, header]() {
        const Expected<void> sent =
            manager->send_response(connection_id, header, BufferView{}, BufferView{}, BufferView{});
        report_posted_frame(sent, connection_id, header.request_id);
    });
    return make_ok();
}

namespace detail {

// Runs `callable` and turns any escaping exception into the caller's fallback result, so a
// handler or interceptor that throws behaves like an ordinary failed Expected or reaches its
// terminal action instead of unwinding the reactor or gateway thread. `on_error` receives the
// exception message, or nullptr for an unknown exception, and is only used for logging.
// `on_exception` supplies the result (or terminal action) after the error is logged; it runs
// both for std::exception and for unknown exceptions.
template <typename Callable, typename OnError, typename OnException>
auto except_guard(Callable&& callable, OnError&& on_error,
                  OnException&& on_exception) -> std::invoke_result_t<Callable> {
    try {
        return std::forward<Callable>(callable)();
    } catch (const std::exception& error) {
        std::forward<OnError>(on_error)(error.what());
        return std::forward<OnException>(on_exception)();
    } catch (...) {
        std::forward<OnError>(on_error)(nullptr);
        return std::forward<OnException>(on_exception)();
    }
}

// Convenience overload for callables returning Expected<T>: a thrown exception becomes
// INTERNAL_ERROR through the normal Expected failure path.
template <typename Callable, typename OnError>
auto except_guard(Callable&& callable, OnError&& on_error) -> std::invoke_result_t<Callable> {
    return except_guard(std::forward<Callable>(callable), std::forward<OnError>(on_error),
                        []() -> ErrorCode { return ErrorCode::INTERNAL_ERROR; });
}

// Runs a cleanup callback when the owning scope exits, including early returns. Cleanup
// code used with this guard must not throw.
template <typename Callback>
class ScopeExit {
public:
    explicit ScopeExit(Callback callback) : callback_(std::move(callback)) {}

    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;
    ScopeExit(ScopeExit&&) = delete;
    ScopeExit& operator=(ScopeExit&&) = delete;

    ~ScopeExit() { callback_(); }

private:
    Callback callback_;
};

class RpcServerCore : public std::enable_shared_from_this<RpcServerCore> {
public:
    using Clock = RpcServer::Clock;
    using Handler = RpcServer::Handler;
    using InPlaceHandler = RpcServer::InPlaceHandler;
    using RequestContext = RpcServer::RequestContext;
    using ServerStream = RpcServer::ServerStream;
    using StreamHandler = RpcServer::StreamHandler;
    using AsyncHandler = RpcServer::AsyncHandler;
    using Options = RpcServer::Options;

    explicit RpcServerCore(Reactor& reactor,
                           ConnectionManager::Options options = ConnectionManager::Options{})
        : RpcServerCore(reactor, only_connections(std::move(options))) {}

    // External reactor mode with an async handler pool.
    explicit RpcServerCore(Reactor& reactor, Options options) : options_(std::move(options)) {
        interceptors_ = options_.interceptors;
        if (!wire_tls()) {
            return;
        }
        if (!wire_resource_limits()) {
            return;
        }
        if (!wire_edge_admission()) {
            return;
        }
        Endpoint endpoint;
        endpoint.reactor = &reactor;
        endpoint.counters = std::make_unique<EndpointCounters>();
        endpoints_.push_back(std::move(endpoint));
        // The frame handler keeps this pointer for the lifetime of the endpoint,
        // so it must never dangle: endpoints_ is filled once, in the constructor,
        // and nothing is pushed after the element the pointer refers to.
        Endpoint* handle = &endpoints_.back();
        handle->manager = std::make_shared<ConnectionManager>(
            reactor,
            [this, handle](Connection& connection, const codec::Frame& frame) {
                return handle_frame(connection, frame, *handle);
            },
            options_.connections);
        handle->manager->set_close_hook([this, handle](std::uint64_t connection_id) {
            drop_connection_streams(connection_id);
            drop_connection_requests(handle->manager.get(), connection_id,
                                     ErrorCode::CONNECTION_CLOSED);
        });
    }

    // One reactor thread per endpoint; a single listener dispatches accepted
    // connections round-robin across them. Kept below SERVER_MAX_ENDPOINT_COUNT.
    explicit RpcServerCore(std::size_t reactor_count,
                           ConnectionManager::Options options = ConnectionManager::Options{})
        : RpcServerCore(reactor_count, only_connections(std::move(options))) {}

    explicit RpcServerCore(std::size_t reactor_count, Options options)
        : options_(std::move(options)), owns_reactors_(true) {
        interceptors_ = options_.interceptors;
        if (!wire_tls()) {
            return;
        }
        if (!wire_resource_limits()) {
            return;
        }
        if (!wire_edge_admission()) {
            return;
        }
        if (reactor_count == 0 || reactor_count > SERVER_MAX_ENDPOINT_COUNT) {
            failed_ = true;
            return;
        }
        endpoints_.reserve(reactor_count);
        for (std::size_t index = 0; index < reactor_count; ++index) {
            auto reactor = std::make_unique<DefaultReactor>();
            if (!reactor->open().has_value()) {
                TINYRPC_LOG_ERROR("cannot open reactor %zu", index);
                failed_ = true;
                return;
            }
            Endpoint endpoint;
            endpoint.reactor = reactor.get();
            endpoint.owned = std::move(reactor);
            endpoint.counters = std::make_unique<EndpointCounters>();
            endpoints_.push_back(std::move(endpoint));
            Endpoint* handle = &endpoints_.back();
            handle->manager = std::make_shared<ConnectionManager>(
                *handle->reactor,
                [this, handle](Connection& connection, const codec::Frame& frame) {
                    return handle_frame(connection, frame, *handle);
                },
                options_.connections);
            handle->manager->set_close_hook([this, handle](std::uint64_t connection_id) {
                drop_connection_streams(connection_id);
                drop_connection_requests(handle->manager.get(), connection_id,
                                         ErrorCode::CONNECTION_CLOSED);
            });
        }
    }

    ~RpcServerCore() { stop(); }

    RpcServerCore(const RpcServerCore&) = delete;
    RpcServerCore& operator=(const RpcServerCore&) = delete;

    Expected<void> register_service(std::string name, Handler handler) {
        if (!handler) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        return publish_service(std::move(name), std::make_shared<Handler>(std::move(handler)),
                               nullptr, "sync");
    }

    // Registers a service whose handler runs on the worker pool. Refused when the
    // server was built without workers: silently running it on the reactor thread
    // would be the opposite of what the caller asked for.
    Expected<void> register_async_service(std::string name, AsyncHandler handler) {
        if (!handler) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (options_.worker_count == 0) {
            TINYRPC_LOG_ERROR("service %s is async but the server has no worker threads",
                              name.c_str());
            return ErrorCode::INVALID_ARGUMENT;
        }
        return publish_service(std::move(name), nullptr,
                               std::make_shared<AsyncHandler>(std::move(handler)), "async");
    }

    // Registers a service that speaks streams. Refused without workers for the same reason
    // async services are: a stream handler blocks between messages, so on the reactor it
    // would stall every connection that reactor owns.
    Expected<void> register_stream_service(std::string name, StreamHandler handler) {
        if (!handler) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (options_.worker_count == 0) {
            TINYRPC_LOG_ERROR("service %s is streaming but the server has no worker threads",
                              name.c_str());
            return ErrorCode::INVALID_ARGUMENT;
        }
        return publish_service(std::move(name), nullptr, nullptr, "stream",
                               std::make_shared<StreamHandler>(std::move(handler)));
    }

    // Registers a service whose payload the generated dispatcher encodes straight into a
    // buffer the reply path owns. Same thread semantics as register_service: it runs on the
    // reactor thread. When no interceptor is attached the buffer belongs to the connection
    // and keeps its capacity between requests; with a chain the buffer is the chain's to
    // hand over, because an interceptor is allowed to replace the payload.
    Expected<void> register_in_place_service(std::string name, InPlaceHandler handler) {
        if (!handler) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        return publish_service(std::move(name), nullptr, nullptr, "sync in place", nullptr,
                               std::make_shared<InPlaceHandler>(std::move(handler)));
    }

    // Registers a service that speaks both ways: unary methods through `handler`,
    // streaming methods through `stream_handler`. One registration, because the wire keys
    // on the service name and a caller learns nothing about which methods stream until the
    // dispatcher answers. Refused without workers, for the same reason a stream service is.
    Expected<void> register_mixed_service(std::string name, Handler handler,
                                          StreamHandler stream_handler) {
        if (!handler || !stream_handler) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (options_.worker_count == 0) {
            TINYRPC_LOG_ERROR("service %s is streaming but the server has no worker threads",
                              name.c_str());
            return ErrorCode::INVALID_ARGUMENT;
        }
        return publish_service(std::move(name), std::make_shared<Handler>(std::move(handler)),
                               nullptr, "mixed",
                               std::make_shared<StreamHandler>(std::move(stream_handler)));
    }

    // The in-place form of register_mixed_service. Same rules: refused without workers
    // because the stream half blocks between messages, and the unary half encodes into the
    // buffer the reply path offers instead of returning one.
    Expected<void> register_mixed_service(std::string name, InPlaceHandler handler,
                                          StreamHandler stream_handler) {
        if (!handler || !stream_handler) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (options_.worker_count == 0) {
            TINYRPC_LOG_ERROR("service %s is streaming but the server has no worker threads",
                              name.c_str());
            return ErrorCode::INVALID_ARGUMENT;
        }
        return publish_service(std::move(name), nullptr, nullptr, "mixed in place",
                               std::make_shared<StreamHandler>(std::move(stream_handler)),
                               std::make_shared<InPlaceHandler>(std::move(handler)));
    }

    // The service names this server answers, in registration order. A gateway that speaks
    // another protocol -- gRPC over HTTP/2, an HTTP/JSON door -- builds its routes from this
    // list instead of keeping a second copy of what was registered here.
    std::vector<std::string> service_names() const {
        std::vector<std::string> names;
        const ServiceTable* table = handlers_ptr_.load(std::memory_order_acquire);
        if (table == nullptr) {
            return names;
        }
        names.reserve(table->size());
        for (const ServiceEntry& entry : *table) {
            names.push_back(entry.name);
        }
        return names;
    }

    // Runs one unary call through the same interceptor chain and handler table a native frame
    // takes, and returns the reply payload. `service` and `method` are what the peer named;
    // `metadata` is whatever the transport could carry -- for gRPC that is the header block,
    // with `authorization` already mapped onto the token the auth link reads.
    //
    // Runs on the calling thread, which for a gateway is the reactor the endpoint owns. That
    // is why a service registered as asynchronous or streaming is refused with NOT_SUPPORTED
    // rather than waited for: those two answer through RequestContext::reply() and
    // ServerStream, and a synchronous caller has no way to wait for that without blocking the
    // reactor every connection on it shares.
    Expected<Buffer> invoke_unary(std::string_view service, std::string_view method,
                                  BufferView request, codec::FrameMetadata metadata = {},
                                  CallHeaders headers = {}) {
        if (failed_ || endpoints_.empty()) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        const ServiceEntry* entry = find_entry(service);
        if (entry == nullptr) {
            return ErrorCode::SERVICE_NOT_FOUND;
        }
        if (entry->handler == nullptr && entry->in_place_handler == nullptr) {
            return ErrorCode::NOT_SUPPORTED;
        }
        // The ids this call runs under, on the metadata the chain and the handler read: an
        // in-process call has no frame to carry them, and the pair a caller of another
        // implementation sent arrived as headers the transport turned into this metadata. The
        // shape is the framed one -- the caller's span is this one's parent and the id is
        // minted here -- so one collector draws both transports as the same two-span hop.
        const trace::Span span = begin_span(metadata);
        if (span.active()) {
            metadata.trace_id = span.trace_id();
            metadata.span_id = span.span_id();
        }
        CallContext call(service, method, metadata, request, headers.peer, headers.reply);
        Buffer in_place;
        Expected<Buffer> answered = except_guard(
            [&]() {
                return interceptors_.invoke(call, [&]() -> Expected<Buffer> {
                    if (entry->in_place_handler != nullptr && entry->handler == nullptr) {
                        in_place.clear();
                        const Expected<void> encoded =
                            (*entry->in_place_handler)(method, request, in_place);
                        if (!encoded) {
                            return encoded.error();
                        }
                        return std::move(in_place);
                    }
                    return (*entry->handler)(method, request);
                });
            },
            [&](const char* what) {
                TINYRPC_LOG_ERROR("%.*s.%.*s threw: %s", static_cast<int>(service.size()),
                                  service.data(), static_cast<int>(method.size()), method.data(),
                                  what != nullptr ? what : "unknown exception");
            });
        // Exported where the answer exists, because there is no later completion on this path:
        // a call that failed carries the status it failed with, so the hop is not recorded as
        // a success the caller never saw.
        export_span(span, service, method,
                    answered ? codec::RpcStatus::OK : codec::to_rpc_status(answered.error()));
        return answered;
    }

    // The same call, answering into a buffer the caller keeps. Two shapes reach here, and both
    // leave the buffer able to serve the next call without allocating: an in-place handler with
    // nothing in the chain that could replace the payload writes straight into it, and anything
    // else produces the reply as a value that is appended to it.
    Expected<void> invoke_unary_into(std::string_view service, std::string_view method,
                                     BufferView request, Buffer& out,
                                     codec::FrameMetadata metadata = {}, CallHeaders headers = {}) {
        if (failed_ || endpoints_.empty()) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        const ServiceEntry* entry = find_entry(service);
        if (entry == nullptr) {
            return ErrorCode::SERVICE_NOT_FOUND;
        }
        if (entry->handler == nullptr && entry->in_place_handler == nullptr) {
            return ErrorCode::NOT_SUPPORTED;
        }
        // Only an in-place handler behind a chain that cannot rewrite the payload may write
        // into the caller's buffer. The tail answers with an empty buffer, the way the
        // connection path does, because here the reply is the buffer, not the chain's value.
        if (entry->in_place_handler != nullptr && entry->handler == nullptr &&
            !interceptors_.rewrites_payload()) {
            CallContext call(service, method, metadata, request, headers.peer, headers.reply);
            out.clear();
            const Expected<Buffer> served = except_guard(
                [&]() -> Expected<Buffer> {
                    return interceptors_.invoke(call, [&]() -> Expected<Buffer> {
                        const Expected<void> encoded =
                            (*entry->in_place_handler)(method, request, out);
                        if (!encoded) {
                            return encoded.error();
                        }
                        return Buffer{};
                    });
                },
                [&](const char* what) {
                    TINYRPC_LOG_ERROR("%.*s.%.*s threw: %s", static_cast<int>(service.size()),
                                      service.data(), static_cast<int>(method.size()),
                                      method.data(), what != nullptr ? what : "unknown exception");
                });
            if (!served) {
                // A handler that threw may have written part of a reply before it did, and the
                // caller must not see those bytes in the next answer.
                out.clear();
                return served.error();
            }
            return Expected<void>{};
        }
        // A by-value handler, or a chain that replaces the payload: the reply exists as a value
        // first, and only the copy into `out` is avoidable. Clearing first keeps a failed call
        // from leaving the previous reply in place.
        out.clear();
        const Expected<Buffer> reply =
            invoke_unary(service, method, request, std::move(metadata), headers);
        if (!reply) {
            return reply.error();
        }
        out.append(reply->view());
        return Expected<void>{};
    }

    // Runs one streaming call over a stream the transport handed over. Everything a handler
    // is entitled to is kept -- the registration lookup, admission through the same chain, the
    // completion hooks, one settlement -- and everything that belongs to a connection this
    // server accepted is left out, because there is none.
    Expected<void> invoke_stream(std::string_view service, std::string_view method,
                                 std::shared_ptr<idl::MessageStream> transport,
                                 codec::FrameMetadata metadata = {}) {
        if (transport == nullptr) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (failed_ || endpoints_.empty()) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        const ServiceEntry* entry = find_entry(service);
        if (entry == nullptr) {
            return ErrorCode::SERVICE_NOT_FOUND;
        }
        if (entry->stream_handler == nullptr) {
            return ErrorCode::NOT_SUPPORTED;
        }
        // Admission only, on a copy of the metadata: auth, scope and the limiters decide before
        // a worker slot is spent on a conversation that may last minutes, and the completion
        // hooks travel on to the stream so they run when the conversation ends.
        codec::FrameMetadata chain_metadata = metadata;
        CallContext call(service, method, chain_metadata, BufferView{});
        const Expected<Buffer> admitted = except_guard(
            [&]() {
                return interceptors_.invoke_deferred(
                    call, [&]() -> Expected<Buffer> { return Buffer{}; });
            },
            [&](const char* what) {
                TINYRPC_LOG_ERROR("stream %.*s.%.*s threw: %s", static_cast<int>(service.size()),
                                  service.data(), static_cast<int>(method.size()), method.data(),
                                  what != nullptr ? what : "unknown exception");
            });
        if (!admitted) {
            run_completion_hooks(call.take_completion_hooks(), admitted);
            return admitted.error();
        }
        auto state = std::make_shared<ServerStream::State>();
        state->service.assign(service);
        state->method.assign(method);
        state->transport = std::move(transport);
        state->started = Clock::now();
        // The stream can end after stop() gave up on its pool, so the settlement reaches the
        // core weakly: a core that is gone means there is nothing left to settle against.
        state->settle = [weak_core = weak_from_this(),
                         weak_state = std::weak_ptr<ServerStream::State>(state)](ErrorCode error) {
            const std::shared_ptr<RpcServerCore> core = weak_core.lock();
            const std::shared_ptr<ServerStream::State> active = weak_state.lock();
            if (core == nullptr || active == nullptr) {
                return;
            }
            // No counters and no connection to forget: a stream this server did not accept is
            // not part of any endpoint's stream accounting.
            core->settle_stream(active, error, nullptr);
        };
        if (const auto identity = call.attributes.find(std::string(kCallerIdentityAttribute));
            identity != call.attributes.end()) {
            state->caller = identity->second;
        }
        if (const auto scope = call.attributes.find(std::string(kCallerScopeAttribute));
            scope != call.attributes.end()) {
            state->scope = scope->second;
        }
        state->completion_hooks = call.take_completion_hooks();
        // A handed-over stream has no connection to be filed under, but a shutdown has to be
        // able to fail it, or a handler parked inside the transport keeps the pool open until
        // the grace runs out. The registry closes under the same lock the sweep takes, so a call
        // racing the sweep is refused here instead of being queued behind it.
        {
            std::lock_guard<std::mutex> lock(streams_mutex_);
            if (streams_closed_) {
                std::vector<CompletionHook> hooks;
                {
                    std::lock_guard<std::mutex> state_lock(state->mutex);
                    hooks = std::move(state->completion_hooks);
                    state->settled = true;
                }
                run_completion_hooks(std::move(hooks), Expected<Buffer>(ErrorCode::RPC_CANCELLED));
                return ErrorCode::RPC_CANCELLED;
            }
            handed_over_.push_back(state);
        }
        // The handler is copied out of the entry before the task is queued: the table is live,
        // and a registration that lands after this call must not change what this call runs.
        const std::shared_ptr<StreamHandler> handler = entry->stream_handler;
        const std::shared_ptr<ThreadPool> pool = pool_for(state->service);
        if (pool == nullptr) {
            const Expected<Buffer> refused(ErrorCode::OVERLOADED);
            std::vector<CompletionHook> hooks;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                hooks = std::move(state->completion_hooks);
                state->settled = true;
            }
            run_completion_hooks(std::move(hooks), refused);
            return ErrorCode::OVERLOADED;
        }
        // The task ends the stream when the handler returns without a verdict, exactly as the
        // task a frame'd stream is dispatched into does.
        const Expected<void> queued = pool->submit([handler, state]() {
            ServerStream stream(state);
            except_guard(
                [&]() {
                    (*handler)(stream);
                    (void)stream.finish();
                },
                [&](const char* what) {
                    TINYRPC_LOG_ERROR(
                        "stream %.*s.%.*s threw: %s", static_cast<int>(state->service.size()),
                        state->service.data(), static_cast<int>(state->method.size()),
                        state->method.data(), what != nullptr ? what : "unknown exception");
                },
                [&]() { (void)stream.fail(ErrorCode::INTERNAL_ERROR); });
        });
        if (!queued) {
            TINYRPC_LOG_WARN("worker pool rejected stream %s.%s", state->service.c_str(),
                             state->method.c_str());
            const Expected<Buffer> refused(ErrorCode::RESOURCE_EXHAUSTED);
            std::vector<CompletionHook> hooks;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                hooks = std::move(state->completion_hooks);
                state->settled = true;
            }
            run_completion_hooks(std::move(hooks), refused);
            return ErrorCode::RESOURCE_EXHAUSTED;
        }
        return make_ok();
    }

    // What the governance links did since the last scrape. The limiters own the only exact
    // count; this asks them for the delta and adds the two gauges.
    //
    // The gauges exist because a counter cannot answer "is the shed off or just idle": both
    // report zero. Both links are always reported, so a zero is a statement and not an
    // absence. The name says "builtin" because that is all it can know: a caller that wired
    // its own limiter by hand is invisible here, which is the one case the duplicate check in
    // start() exists for.
    void publish_governance_metrics(metrics::Registry& registry) const {
        (void)registry.set_gauge(
            "tinyrpc_rpc_governance_builtin_wired",
            "Whether the server wired this governance link itself (0 means off or caller owned)",
            {{"link", rpc::PEER_LIMIT_LINK_NAME}}, peer_limiter_ != nullptr ? 1.0 : 0.0);
        (void)registry.set_gauge(
            "tinyrpc_rpc_governance_builtin_wired",
            "Whether the server wired this governance link itself (0 means off or caller owned)",
            {{"link", rpc::IDENTITY_LIMIT_LINK_NAME}}, identity_limiter_ != nullptr ? 1.0 : 0.0);
        (void)registry.set_gauge(
            "tinyrpc_rpc_governance_builtin_wired",
            "Whether the server wired this governance link itself (0 means off or caller owned)",
            {{"link", rpc::METHOD_QUOTA_LINK_NAME}}, method_quota_ != nullptr ? 1.0 : 0.0);
        if (peer_limiter_ != nullptr) {
            peer_limiter_->publish_metrics(registry);
        }
        if (identity_limiter_ != nullptr) {
            identity_limiter_->publish_metrics(registry);
        }
        if (method_quota_ != nullptr) {
            method_quota_->publish_metrics(registry);
        }
    }

    // Adds a server owned link to the chain unless the caller already filled that slot.
    // Refusing rather than skipping is deliberate: silently keeping both limiters would run
    // two buckets over one traffic stream, and silently dropping the caller's would change
    // behaviour the caller asked for. Neither is a guess worth making at startup.
    bool add_governed_link(InterceptorLink link) {
        const std::string slot = link.name;
        if (interceptors_.has(slot)) {
            TINYRPC_LOG_ERROR(
                "interceptor slot %s is already wired; remove that link or turn the built-in "
                "one off in Options",
                slot.c_str());
            wire_error_ = ErrorCode::ALREADY_EXISTS;
            return false;
        }
        interceptors_.add(std::move(link));
        return true;
    }

    // Decides, once, where the record layer comes from, and leaves the connection manager a
    // factory that asks the assembly again for every accept.
    //
    // The manager takes a factory and not a configuration, so that is the only seam there is: a
    // factory the caller installed directly becomes the custom layer, and the slot is replaced by
    // one that resolves per accept. Per accept is the point -- a factory resolved once would freeze
    // a reload out of everything accepted afterwards.
    bool wire_tls() {
        custom_layer_ = options_.connections.transport_factory
                            ? tls::Custom::from_factory(std::make_shared<const tls::Factory>(
                                  options_.connections.transport_factory))
                            : tls::Custom{};
        // Refused at construction rather than at the first accept: two sources is a wiring
        // mistake, and a server that starts and then drops every connection reads worse than one
        // that will not start.
        if (!resolve_tls(options_.tls, custom_layer_, tls::Endpoint::accept())) {
            wire_error_ = ErrorCode::INVALID_ARGUMENT;
            return false;
        }
        if (!options_.tls.enabled() && !custom_layer_.given()) {
            return true;  // plain TCP, and no factory: leave the manager's fast path alone
        }
        options_.connections.transport_factory =
            [this](FdGuard socket) -> std::unique_ptr<Transport> {
            const auto wired = resolve_tls(options_.tls, custom_layer_, tls::Endpoint::accept());
            if (!wired) {
                // A reload cannot introduce a second source or change the role, so reaching this
                // means the rules were broken. The manager turns a null into a refusal and logs it.
                return nullptr;
            }
            if (wired.value() != nullptr) {
                return (*wired.value())(std::move(socket));
            }
            return std::make_unique<PlainTransport>(std::move(socket));
        };
        return true;
    }

    // Wires the limiters the standard options ask for. Called from both constructors right
    // after the caller's chain is copied, and appends, so the caller's links stay outermost:
    // an auth link that refuses first costs a peer no bucket token.
    bool wire_resource_limits() {
        if (options_.use_peer_limit) {
            peer_limiter_ = std::make_shared<governance::PeerRateLimiter>(options_.peer_limit);
            if (!add_governed_link(make_peer_limit_interceptor(peer_limiter_))) {
                return false;
            }
        }
        if (options_.use_identity_limit) {
            identity_limiter_ =
                std::make_shared<governance::IdentityRateLimiter>(options_.identity_limit);
            if (!add_governed_link(make_identity_limit_interceptor(identity_limiter_))) {
                return false;
            }
        }
        if (options_.use_method_quota) {
            method_quota_ = std::make_shared<ConcurrencyLimiter>(options_.method_quota);
            if (!add_governed_link(make_limit_interceptor(method_quota_))) {
                return false;
            }
        }
        return true;
    }

    // Hands the connection manager the policy as the seam it can use: a factory that answers,
    // for each accepted socket and before a transport exists for it, the accounting that socket
    // will be judged against. The manager refuses the socket when the answer is empty, which is
    // how a peer over its connection share costs no handshake.
    //
    // A factory the caller installed directly is refused rather than merged with: the policy
    // charges a socket once, and two factories would answer the same question with two unrelated
    // verdicts, so the caller's own accounting would silently stop being judged.
    bool wire_edge_admission() {
        if (options_.edge_policy == nullptr) {
            return true;
        }
        if (options_.connections.admission_factory != nullptr) {
            TINYRPC_LOG_ERROR(
                "connection admission is already wired; remove that factory or the edge policy "
                "in Options");
            wire_error_ = ErrorCode::ALREADY_EXISTS;
            return false;
        }
        const std::shared_ptr<governance::EdgePolicy> policy = options_.edge_policy;
        options_.connections.admission_factory =
            [policy](std::string_view peer) -> std::shared_ptr<net::AdmissionAccounting> {
            governance::EdgeConnection admitted =
                governance::admit_edge(policy, peer, governance::edge_now_ms());
            if (!admitted.valid()) {
                return nullptr;
            }
            return std::make_shared<EdgeAdmission>(std::move(admitted));
        };
        return true;
    }

    Expected<void> start(std::string_view ip, std::uint16_t port) {
        // Checked before the failed_ flag so a misconfiguration is reported as itself rather
        // than as a socket error the operator would go looking for in the wrong place.
        if (wire_error_ != ErrorCode::OK) {
            return wire_error_;
        }
        if (failed_ || endpoints_.empty()) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        // A restart reopens the stream registry: stop() closed it so a START could not slip
        // in behind the sweep, and that refusal must not outlive the shutdown it belonged to.
        {
            std::lock_guard<std::mutex> lock(streams_mutex_);
            streams_closed_ = false;
            // Every handed-over stream was failed when the registry closed, and a handler that
            // has not returned yet unregisters itself when it settles; nothing may survive here
            // into the next run.
            handed_over_.clear();
        }
        if (endpoints_.size() == 1) {
            const Expected<void> started = endpoints_[0].manager->start(ip, port);
            if (!started) {
                TINYRPC_LOG_ERROR("reactor 0 failed to start on %s:%u", std::string(ip).c_str(),
                                  port);
                return started.error();
            }
            port_ = endpoints_[0].manager->port();
            set_endpoint_labels(ip, port_);
            const Expected<void> workers = start_workers();
            if (!workers) {
                endpoints_[0].manager->stop();
                port_ = 0;
                return workers.error();
            }
            TINYRPC_LOG_INFO("rpc server ready: 1 reactor(s), %zu service(s), port %u",
                             service_count(), port_);
            return make_ok();
        }

        // One listener owned by the server, dispatched round-robin to the
        // reactors.
        auto listener = listen_tcp(ip, port, SERVER_LISTEN_BACKLOG);
        if (!listener.has_value()) {
            TINYRPC_LOG_ERROR("failed to create the shared listener on %s:%u",
                              std::string(ip).c_str(), port);
            return listener.error();
        }
        port_ = listener->port();
        set_endpoint_labels(ip, port_);
        std::size_t started_endpoints = 0;
        for (std::size_t index = 0; index < endpoints_.size(); ++index) {
            const Expected<void> started = endpoints_[index].manager->start_shared(port_);
            if (!started) {
                TINYRPC_LOG_ERROR("reactor %zu failed to start on port %u", index, port_);
                // Leave the pool in the state it had before start(): timers of
                // the reactors that did start are torn down, the port is
                // cleared, and the caller can retry or destroy the server.
                rollback_start(started_endpoints);
                return started.error();
            }
            ++started_endpoints;
        }

        // Resolved here rather than per accept: the placement decision is made once, and a
        // restart starts from zero comparisons so a scrape never sees a negative delta.
        if (options_.accept_weighted) {
            accept_mode_ = AcceptMode::WEIGHTED;
        } else if (options_.accept_shadow) {
            accept_mode_ = AcceptMode::SHADOW;
        } else {
            accept_mode_ = AcceptMode::ROUND_ROBIN;
        }
        if (options_.accept_weighted && options_.accept_shadow) {
            TINYRPC_LOG_WARN(
                "accept_shadow is redundant with accept_weighted: the comparison is counted "
                "against the round robin cursor either way");
        }
        accept_comparisons_.store(0, std::memory_order_relaxed);
        accept_divergences_.store(0, std::memory_order_relaxed);
        published_accept_comparisons_.store(0, std::memory_order_relaxed);
        published_accept_divergences_.store(0, std::memory_order_relaxed);
        accept_dispatcher_ = ::tinyrpc::net::internal::AcceptDispatcher(endpoints_.size());
        acceptor_ = std::make_unique<tinyrpc::Acceptor>(
            *endpoints_[0].reactor, std::move(*listener), [this] { return accept_round_robin(); });
        const Expected<void> added = acceptor_->start();
        if (!added.has_value()) {
            acceptor_.reset();
            rollback_start(started_endpoints);
            return added.error();
        }
        const Expected<void> workers = start_workers();
        if (!workers) {
            acceptor_.reset();
            // A rejected service table leaves the default pool running next to a listener
            // that is about to be rolled back, so both go here.
            release_pools();
            rollback_start(started_endpoints);
            return workers.error();
        }
        TINYRPC_LOG_INFO("rpc server ready: %zu reactor(s), %zu service(s), port %u",
                         endpoints_.size(), service_count(), port_);
        return make_ok();
    }

    // Starts the async worker pool once the listener is up, so a failed bind
    // never leaves threads behind. The pool is sized exactly to worker_count:
    // a burst waits in the bounded queue and is then rejected with OVERLOADED
    // instead of a thread count that drifts with the load.
    //
    // Services named in Options::service_workers get a pool of their own. The default pool
    // still exists and still handles everything else, so a service that is not isolated
    // behaves exactly as before. Isolation is per service and not per method: threads
    // multiplied by method count would exceed any sensible process budget, and methods of
    // one service usually share the same downstream.
    Expected<void> start_workers() {
        // The table is checked before the early return: a server without workers cannot run
        // an isolated pool at all, and a service table that was accepted at registration
        // time must not be silently dropped at start.
        const Expected<void> validated = validate_service_workers();
        if (!validated) {
            return validated.error();
        }
        if (options_.worker_count == 0) {
            return make_ok();
        }
        ThreadPool::Options pool = options_.workers;
        pool.min_workers = options_.worker_count;
        pool.max_workers = options_.worker_count;
        // Started outside the lock and published under it, so a dispatch either sees no pool at
        // all or sees one that is already running.
        auto default_pool = std::make_shared<ThreadPool>(pool);
        const Expected<void> started = default_pool->start();
        if (!started) {
            return started.error();
        }
        {
            std::lock_guard<std::mutex> lock(pools_mutex_);
            workers_ = std::move(default_pool);
        }
        TINYRPC_LOG_INFO("async handler pool ready: %zu worker(s)", options_.worker_count);
        return start_service_pools();
    }

    // One pool per isolated service. Refused, not trimmed, when the table is outside the
    // bounds: an operator who asked for six pools must not get four and a log line, because
    // then the isolation they measured in staging is not the one they get in production.
    Expected<void> validate_service_workers() const {
        if (options_.service_workers.empty()) {
            return make_ok();
        }
        if (options_.worker_count == 0) {
            TINYRPC_LOG_ERROR(
                "service_workers is set but the server has no worker threads to isolate");
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (options_.service_workers.size() > SERVER_MAX_SERVICE_POOL_COUNT) {
            TINYRPC_LOG_ERROR("service_workers names %zu services, the ceiling is %zu",
                              options_.service_workers.size(), SERVER_MAX_SERVICE_POOL_COUNT);
            return ErrorCode::INVALID_ARGUMENT;
        }
        for (const auto& entry : options_.service_workers) {
            if (entry.first.empty()) {
                TINYRPC_LOG_ERROR("service_workers has an empty service name");
                return ErrorCode::INVALID_ARGUMENT;
            }
            if (entry.second == 0 || entry.second > THREAD_POOL_MAX_WORKER_COUNT) {
                TINYRPC_LOG_ERROR("service_workers[%s] is %zu, outside [1, %zu]",
                                  entry.first.c_str(), entry.second, THREAD_POOL_MAX_WORKER_COUNT);
                return ErrorCode::INVALID_ARGUMENT;
            }
        }
        return make_ok();
    }

    Expected<void> start_service_pools() {
        if (options_.service_workers.empty()) {
            return make_ok();
        }
        for (const auto& entry : options_.service_workers) {
            ThreadPool::Options pool = options_.workers;
            pool.min_workers = entry.second;
            pool.max_workers = entry.second;
            // The queue scales with the workers rather than with the default pool: an
            // isolated pool exists to keep one service's backlog from becoming everyone's.
            pool.queue_capacity = entry.second * THREAD_POOL_QUEUE_PER_WORKER;
            auto service_pool = std::make_shared<ThreadPool>(pool);
            const Expected<void> started = service_pool->start();
            if (!started) {
                TINYRPC_LOG_ERROR("service pool for %s failed to start", entry.first.c_str());
                release_pools();
                return started.error();
            }
            std::lock_guard<std::mutex> lock(pools_mutex_);
            service_pools_.emplace(entry.first, std::move(service_pool));
        }
        std::size_t isolated = 0;
        {
            std::lock_guard<std::mutex> lock(pools_mutex_);
            isolated = service_pools_.size();
        }
        TINYRPC_LOG_INFO("isolated %zu service(s) into their own pools", isolated);
        return make_ok();
    }

    // Empties both tables under the lock, then stops every pool it dropped. The wait is
    // bounded: a worker is not interruptible once it is inside a task, and the task that can
    // outlive a shutdown is a stream handler parked on a peer that never speaks again. A pool
    // that does not come back is still released -- its worker holds the pool's state through a
    // shared_ptr, so what outlives the shutdown is that one thread running caller code and not
    // the pool itself, which is destroyed here.
    void release_pools() {
        std::vector<std::shared_ptr<ThreadPool>> dropped;
        {
            std::lock_guard<std::mutex> lock(pools_mutex_);
            for (auto& entry : service_pools_) {
                dropped.push_back(std::move(entry.second));
            }
            service_pools_.clear();
            if (workers_ != nullptr) {
                dropped.push_back(std::move(workers_));
            }
            workers_.reset();
        }
        for (const std::shared_ptr<ThreadPool>& pool : dropped) {
            if (pool == nullptr) {
                continue;
            }
            if (!pool->stop_for(std::chrono::milliseconds(THREAD_POOL_STOP_GRACE_MS))) {
                TINYRPC_LOG_WARN(
                    "worker pool did not come back within %u ms; its remaining worker owns the "
                    "pool state and releases it when the handler returns",
                    THREAD_POOL_STOP_GRACE_MS);
            }
        }
    }

    // The pool that runs a service's handlers, held for the length of the dispatch. A service
    // without its own pool shares the default one, which is what makes adding an entry to the
    // table the only change needed to isolate it. Null means the server has no workers at all,
    // which a dispatch answers with OVERLOADED.
    std::shared_ptr<ThreadPool> pool_for(std::string_view service) const {
        std::lock_guard<std::mutex> lock(pools_mutex_);
        const auto iterator = service_pools_.find(std::string(service));
        if (iterator != service_pools_.end()) {
            return iterator->second;
        }
        return workers_;
    }

    // Spawns one thread per owned reactor. No-op in the external reactor mode,
    // where the caller drives reactor.run() itself.
    void start_background() {
        if (!owns_reactors_) {
            return;
        }
        for (Endpoint& endpoint : endpoints_) {
            if (endpoint.reactor == nullptr) {
                continue;
            }
            threads_.emplace_back([reactor = endpoint.reactor] {
                // This thread dispatches IO for its lifetime, so it announces that a full log
                // queue must not park it. A caller driving reactor.run() itself does the same.
                ::tinyrpc::log::detail::set_thread_must_not_block(true);
                (void)reactor->run();
            });
        }
    }

    // Closes the listeners and the reactors. Async replies that are still queued
    // or running are not awaited: stop() is the hard path, shutdown() is the one
    // that drains. The pool goes first so the completions it produces land on a
    // reactor that is still running.
    void stop() {
        // Stream handlers block between messages, so they have to be woken before the pool
        // is joined: without this a stream with a live deadline would hold the shutdown for
        // as long as the deadline, and one opened after draining started would never see a
        // message at all.
        cancel_all_streams();
        release_pools();
        if (!owns_reactors_) {
            // The caller drives the loop itself, so it is also the one that stops it: the
            // managers below are cleared on this thread, and ConnectionManager::stop() is a
            // reactor-thread call. Stop and join the loop first, as owns_reactors_ does here.
            acceptor_.reset();
            for (Endpoint& endpoint : endpoints_) {
                endpoint.manager->stop();
            }
            return;
        }
        for (Endpoint& endpoint : endpoints_) {
            if (endpoint.reactor != nullptr) {
                endpoint.reactor->stop();
            }
        }
        for (std::thread& thread : threads_) {
            if (thread.joinable()) {
                thread.join();
            }
        }
        threads_.clear();
        // The reactor threads are gone, so it is safe to unregister and close
        // the shared listener from here.
        acceptor_.reset();
        for (Endpoint& endpoint : endpoints_) {
            endpoint.manager->stop();
        }
    }

    // Stops accepting new work, waits up to `grace` for requests that are
    // already inside a handler to finish and write their response, then closes
    // the reactor pool. Requests that arrive while draining are answered with
    // OVERLOADED instead of being silently dropped. Idempotent.
    void shutdown(std::chrono::milliseconds grace) {
        if (shutdown_started_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        draining_.store(true, std::memory_order_release);
        const auto deadline = std::chrono::steady_clock::now() + grace;
        while (total_inflight() > 0 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const std::uint32_t remaining = total_inflight();
        if (remaining > 0) {
            // Grace is over: close their reply gates, cancel their deadline timers
            // and settle their hooks/metrics before returning, so a late handler
            // reply cannot touch a torn-down server. The cancel is silent, as a
            // retired call never writes a response frame.
            retire_all_inflight(ErrorCode::RPC_CANCELLED);
        }
        const std::uint32_t left = total_inflight();
        if (left > 0) {
            TINYRPC_LOG_WARN("graceful shutdown timed out with %u request(s) in flight", left);
        } else if (remaining > 0) {
            TINYRPC_LOG_INFO("graceful shutdown retired %u request(s) left in flight", remaining);
        } else {
            TINYRPC_LOG_INFO("graceful shutdown drained %zu reactor(s)", endpoints_.size());
        }
        if (owns_reactors_) {
            stop();
        } else {
            TINYRPC_LOG_INFO("reactor is owned by the caller; stop the loop and call stop()");
        }
    }

    bool draining() const noexcept { return draining_.load(std::memory_order_acquire); }

    std::uint32_t inflight_requests() const noexcept { return total_inflight(); }

    std::uint16_t port() const noexcept { return port_; }

    std::shared_ptr<governance::PeerRateLimiter> peer_limiter() const noexcept {
        return peer_limiter_;
    }

    std::shared_ptr<governance::IdentityRateLimiter> identity_limiter() const noexcept {
        return identity_limiter_;
    }

    std::shared_ptr<ConcurrencyLimiter> method_quota_limiter() const noexcept {
        return method_quota_;
    }

    std::size_t service_count() const noexcept {
        const ServiceTable* table = handlers_ptr_.load(std::memory_order_acquire);
        return table == nullptr ? 0 : table->size();
    }

    std::size_t reactor_count() const noexcept { return endpoints_.size(); }

    std::uint64_t request_count() const noexcept {
        std::uint64_t total = 0;
        for (const Endpoint& endpoint : endpoints_) {
            if (endpoint.counters != nullptr) {
                total += endpoint.counters->requests.load(std::memory_order_relaxed);
            }
        }
        return total;
    }

    std::uint64_t failure_count() const noexcept {
        std::uint64_t total = 0;
        for (const Endpoint& endpoint : endpoints_) {
            if (endpoint.counters != nullptr) {
                total += endpoint.counters->failures.load(std::memory_order_relaxed);
            }
        }
        return total;
    }

    // Optional Prometheus counters. Passing nullptr detaches the registry; the
    // internal atomics keep working either way. The registry must outlive the
    // server, or be detached before it is destroyed: each reactor caches the
    // series handles it resolved and hands them back when the pointer changes.
    void set_metrics(metrics::Registry* registry) noexcept {
        metrics_.store(registry, std::memory_order_release);
    }

    // Where the line written when a stream ends goes. Admission of a stream is already
    // audited by the audit link in the chain; this sink is only for the closing line, so a
    // server without one keeps the admission records and loses the durations. The sink is
    // called from whichever worker ended the stream, so it must be thread safe -- the
    // audit sinks in this repository are.
    void set_stream_audit_sink(audit::Sink sink) {
        auto boxed = std::make_shared<audit::Sink>(std::move(sink));
        std::lock_guard<std::mutex> lock(stream_audit_mutex_);
        stream_audit_ = std::move(boxed);
    }

    // Publishes gauges that are cheap to read at scrape time. Called by the
    // HTTP admin server from its /metrics handler.
    void publish_metrics(metrics::Registry& registry) const {
        std::uint64_t live = 0;
        for (std::size_t index = 0; index < endpoints_.size(); ++index) {
            const Endpoint& endpoint = endpoints_[index];
            const std::uint64_t endpoint_live = endpoint.manager->connection_count();
            live += endpoint_live;
            if (endpoint.counters->endpoint.empty()) {
                continue;
            }
            // Per endpoint gauge so a scrape can tell an uneven dispatcher from
            // an evenly loaded pool; the process wide sum stays available below.
            (void)registry.set_gauge("tinyrpc_server_endpoint_active_connections",
                                     "Live server connections per listening endpoint",
                                     {{"endpoint", endpoint.counters->endpoint}},
                                     static_cast<double>(endpoint_live));
            // What a weighted dispatcher ranks by, beside what round robin actually did. The
            // reactor label is what tells the reactors apart: every one of them shares the
            // listening address, so the endpoint alone would name them all the same.
            (void)registry.set_gauge(
                "tinyrpc_server_reactor_load",
                "Connection and stream load a weighted dispatcher ranks by",
                {{"endpoint", endpoint.counters->endpoint}, {"reactor", std::to_string(index)}},
                static_cast<double>(endpoint_score(index)));
        }
        (void)registry.set_gauge("tinyrpc_server_active_connections", "Live server connections",
                                 static_cast<double>(live));
        (void)registry.set_gauge("tinyrpc_server_reactors", "Reactor threads in the pool",
                                 static_cast<double>(endpoints_.size()));
        (void)registry.set_gauge("tinyrpc_server_services", "Registered services",
                                 static_cast<double>(service_count()));
        publish_governance_metrics(registry);
        // Streams that waited for window credit since the last scrape. The send path only
        // bumps an atomic, so the delta is taken here where the registry is in hand.
        const std::uint64_t stalls = window_stalls_.load(std::memory_order_relaxed);
        const std::uint64_t seen =
            published_window_stalls_.exchange(stalls, std::memory_order_relaxed);
        if (stalls != seen) {
            (void)registry.add_counter("tinyrpc_rpc_stream_window_stalls_total",
                                       "Stream sends that waited for window credit", stalls - seen);
        }
        // Frames whose CRC-32 did not match the bytes that arrived, so a corrupted link shows
        // up as a number and not only as a closed connection in the log. Published as a delta
        // for the same reason as the stalls above.
        const std::uint64_t mismatched =
            frame_checksum_mismatches().load(std::memory_order_relaxed);
        const std::uint64_t reported =
            published_checksum_mismatches_.exchange(mismatched, std::memory_order_relaxed);
        if (mismatched != reported) {
            (void)registry.add_counter("tinyrpc_rpc_frame_checksum_mismatch_total",
                                       "Frames dropped because their CRC-32 did not match",
                                       mismatched - reported);
        }
        // Which placement rule is in force, as a label so a scrape does not have to know that
        // a number stands for a mode. It also answers "why are the divergence counters zero"
        // without reading the source: round robin never compares.
        const char* mode = "round_robin";
        if (accept_mode_ == AcceptMode::SHADOW) {
            mode = "shadow";
        } else if (accept_mode_ == AcceptMode::WEIGHTED) {
            mode = "weighted";
        }
        (void)registry.set_gauge("tinyrpc_server_accept_mode",
                                 "How the accept side places a new connection", {{"mode", mode}},
                                 1.0);
        // How often the score based placement agreed with round robin since the last scrape.
        // The accept thread only bumps atomics, so the deltas are taken here, next to the
        // registry that consumes them.
        const std::uint64_t comparisons = accept_comparisons_.load(std::memory_order_relaxed);
        const std::uint64_t compared =
            published_accept_comparisons_.exchange(comparisons, std::memory_order_relaxed);
        const std::uint64_t divergences = accept_divergences_.load(std::memory_order_relaxed);
        const std::uint64_t moved = divergences - published_accept_divergences_.exchange(
                                                      divergences, std::memory_order_relaxed);
        const std::uint64_t agreed = comparisons - compared - moved;
        if (agreed != 0) {
            (void)registry.add_counter(
                "tinyrpc_rpc_accept_divergence_total",
                "Accepted connections whose scored placement agreed with, or differed from, "
                "round robin",
                {{"outcome", "agree"}}, agreed);
        }
        if (moved != 0) {
            (void)registry.add_counter(
                "tinyrpc_rpc_accept_divergence_total",
                "Accepted connections whose scored placement agreed with, or differed from, "
                "round robin",
                {{"outcome", "diverged"}}, moved);
        }
        publish_pool_metrics(registry);
    }

    // Per pool gauges and shed counts. A dedicated pool is invisible from outside unless
    // its backlog and its refusals are published: an operator who isolated a service
    // wants to see that the isolation is the thing protecting the rest, not a queue that
    // silently grew. Counters are absolute inside ThreadPool and the registry takes
    // deltas, so the last published value is kept per service.
    void publish_pool_metrics(metrics::Registry& registry) const {
        // Copies the table under the lock and reads the pools outside it: a scrape is not a
        // dispatch path, but it visits the same table the reactor threads visit, and a stop()
        // on another thread empties it. The shared_ptr keeps a pool alive while its counters are
        // read, so the numbers are of a pool that existed for the whole scrape.
        std::unordered_map<std::string, std::shared_ptr<ThreadPool>> pools;
        {
            std::lock_guard<std::mutex> lock(pools_mutex_);
            pools = service_pools_;
        }
        for (const auto& entry : pools) {
            const ThreadPool& pool = *entry.second;
            (void)registry.set_gauge(
                "tinyrpc_rpc_pool_pending", "Async calls waiting in a service's own pool",
                {{"service", entry.first}}, static_cast<double>(pool.pending_count()));
            const std::uint64_t rejected = pool.rejected_count();
            std::uint64_t delta = 0;
            {
                std::lock_guard<std::mutex> lock(pool_metrics_mutex_);
                std::uint64_t& last = published_pool_rejected_[entry.first];
                delta = rejected - last;
                last = rejected;
            }
            if (delta == 0) {
                continue;
            }
            (void)registry.add_counter("tinyrpc_rpc_pool_rejected_total",
                                       "Async calls a service's own pool refused",
                                       {{"service", entry.first}}, delta);
        }
    }

    // Only meaningful in the external reactor mode; the first endpoint manager.
    ConnectionManager* connections() noexcept {
        return endpoints_.empty() ? nullptr : endpoints_.front().manager.get();
    }

    // Per endpoint accepted connections, exposed so tests and metrics can see
    // that the round-robin dispatcher spreads peers across the pool.
    std::uint64_t accepted_count(std::size_t index) const noexcept {
        if (index >= endpoints_.size()) {
            return 0;
        }
        return endpoints_[index].manager->accepted_count();
    }

    std::uint64_t accepted_count() const noexcept {
        std::uint64_t total = 0;
        for (const Endpoint& endpoint : endpoints_) {
            total += endpoint.manager->accepted_count();
        }
        return total;
    }

    // Accepts where the score based placement was known, and how many of those differed from
    // the round robin answer. Zero on a default server, where no score is ever read.
    std::uint64_t accept_comparisons() const noexcept {
        return accept_comparisons_.load(std::memory_order_relaxed);
    }

    std::uint64_t accept_divergences() const noexcept {
        return accept_divergences_.load(std::memory_order_relaxed);
    }

private:
    // How the accept side places a connection, resolved once from Options in start(). One
    // value instead of two independent flags keeps "weighting wins over shadow" expressed in
    // a single place and leaves the accept path reading a byte instead of re-deciding.
    enum class AcceptMode : std::uint8_t { ROUND_ROBIN, SHADOW, WEIGHTED };

    using MetricSeries = metrics::Registry::Series;

    // Per (service, method) handles, resolved on first use on this endpoint's
    // reactor thread.
    struct MethodHandles {
        std::string service;
        std::string method;
        MetricSeries* requests = nullptr;
        MetricSeries* latency = nullptr;
        // Streams get their own latency family rather than sharing the unary one: a stream
        // that lasts a minute would otherwise look like a handler that took a minute.
        MetricSeries* stream_latency = nullptr;
        MetricSeries* messages_in = nullptr;
        MetricSeries* messages_out = nullptr;
    };

    // Resolved metric handles for one endpoint. A handle is owned by the registry
    // and stays valid until the registry dies, so the cache is only reused while
    // the registry it was resolved against is still the attached one.
    struct MetricHandles {
        metrics::Registry* registry = nullptr;
        MetricSeries* requests = nullptr;
        MetricSeries* failures = nullptr;
        MetricSeries* latency = nullptr;
        MetricSeries* queue = nullptr;
        // Streams open right now, and how long they lasted. Both per endpoint only: the
        // per method split lives on MethodHandles, the same way unary latency does.
        MetricSeries* streams = nullptr;
        MetricSeries* stream_latency = nullptr;
        // One slot per status, sized off the last enumerator: a status added above it without
        // widening this would be counted nowhere, which is a gap nobody notices until a series
        // is missing from a scrape.
        std::array<MetricSeries*,
                   static_cast<std::size_t>(codec::RpcStatus::RESOURCE_EXHAUSTED) + 1>
            status{};
        std::vector<MethodHandles> methods;
    };

    // Per reactor, padded to its own cache line: the request path updates
    // these counters on every call, so sharing one global atomic across all
    // reactors would serialize them on a single cache line.
    //
    // Each endpoint's counters are written only by that endpoint's reactor
    // thread, so a relaxed load + store is enough and avoids the exclusive
    // monitor that an atomic read-modify-write (fetch_add) needs on aarch64.
    // The metric handles that sit beside them are single writer for the same
    // reason, which is why resolving a series needs no lock.
    struct alignas(64) EndpointCounters {
        std::atomic<std::uint64_t> requests{0};
        std::atomic<std::uint64_t> failures{0};
        // Streams open on this endpoint. Written by the reactor that accepted them and by
        // the workers that end them, so like every counter here it moves by an atomic
        // read-modify-write rather than by a store of a load.
        std::atomic<std::uint64_t> active_streams{0};
        std::atomic<std::uint32_t> inflight{0};
        // "ip:port" this endpoint answers on. Written once by start(), before
        // the reactor serves traffic, and read by the request path afterwards.
        std::string endpoint;
        MetricHandles metrics;
    };

    static void bump(std::atomic<std::uint64_t>& counter) noexcept {
        counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }

    // Returns the handle cache for `registry`, clearing it when the registry was
    // detached or replaced so that no handle outlives the registry that owns it.
    static MetricHandles& handles_for(EndpointCounters& counters, metrics::Registry* registry) {
        MetricHandles& handles = counters.metrics;
        if (handles.registry != registry) {
            handles = MetricHandles{};
            handles.registry = registry;
        }
        return handles;
    }

    // Resolves one series and caches the pointer. A resolution that fails (bad
    // name, quota exhausted) leaves the slot empty and is reported once per
    // attach, never on a per request path.
    static MetricSeries* resolve(metrics::Registry& registry, MetricSeries*& slot,
                                 std::string_view name, std::string_view help,
                                 metrics::Registry::Type type, metrics::Registry::Labels labels) {
        if (slot != nullptr) {
            return slot;
        }
        const Expected<MetricSeries*> sample = registry.series(name, help, type, labels);
        if (!sample) {
            TINYRPC_LOG_WARN("cannot register metric %.*s: %s", static_cast<int>(name.size()),
                             name.data(), std::string(to_string(sample.error())).c_str());
            return nullptr;
        }
        slot = sample.value();
        return slot;
    }

    // A refusal that means "capacity", as opposed to "something is wrong": the two codes the
    // governance links answer with when a peer asks for more than it may have, and the one the
    // worker pool answers with when it is full. They repeat with the traffic, so their log line
    // is gated; a defect keeps a line per request.
    static bool is_capacity_refusal(ErrorCode error) noexcept {
        return error == ErrorCode::RESOURCE_EXHAUSTED || error == ErrorCode::OVERLOADED;
    }

    void note_request(EndpointCounters& counters) {
        bump(counters.requests);
        metrics::Registry* registry = metrics_.load(std::memory_order_acquire);
        if (registry == nullptr) {
            handles_for(counters, nullptr);
            return;
        }
        MetricHandles& handles = handles_for(counters, registry);
        if (MetricSeries* sample =
                resolve(*registry, handles.requests, "tinyrpc_rpc_requests_total",
                        "Unary RPC requests received", metrics::Registry::Type::Counter,
                        {{"endpoint", counters.endpoint}})) {
            sample->add();
        }
    }

    void note_failure(EndpointCounters& counters) {
        bump(counters.failures);
        metrics::Registry* registry = metrics_.load(std::memory_order_acquire);
        if (registry == nullptr) {
            return;
        }
        MetricHandles& handles = handles_for(counters, registry);
        if (MetricSeries* sample =
                resolve(*registry, handles.failures, "tinyrpc_rpc_failures_total",
                        "Unary RPC requests that failed", metrics::Registry::Type::Counter,
                        {{"endpoint", counters.endpoint}})) {
            sample->add();
        }
    }

    // Records the per-status counter, and for a service that is actually
    // registered the per (service, method) counter and one latency observation.
    // An unknown service is deliberately not broken out by name: the label would
    // be peer controlled and would let a stream of junk requests grow the
    // registry.
    //
    // The latency observations also carry the request's span, when the sampler kept it, as the
    // exemplar of the bucket they landed in: that is the link from a slow bucket in a latency
    // chart to one of the requests that filled it. An unsampled span is left out on purpose --
    // nothing was exported for it, so an exemplar naming its ids would open an empty trace.
    void note_rpc(EndpointCounters& counters, std::string_view service, std::string_view method,
                  bool known_service, codec::RpcStatus status, double handler_seconds,
                  const trace::Span& span) {
        metrics::Registry* registry = metrics_.load(std::memory_order_acquire);
        if (registry == nullptr) {
            return;
        }
        const metrics::TraceContext context = exemplar_context(span);
        MetricHandles& handles = handles_for(counters, registry);

        const std::size_t index = static_cast<std::size_t>(status);
        if (index < handles.status.size()) {
            if (MetricSeries* sample =
                    resolve(*registry, handles.status[index], "tinyrpc_rpc_status_total",
                            "Unary RPC responses by status", metrics::Registry::Type::Counter,
                            {{"endpoint", counters.endpoint}, {"status", status_label(status)}})) {
                sample->add();
            }
        }
        if (!known_service) {
            return;
        }
        // Per endpoint latency keeps a slice per listener without multiplying the
        // per method families, which would put endpoint count * method count
        // series in the registry.
        if (MetricSeries* sample =
                resolve(*registry, handles.latency, "tinyrpc_rpc_endpoint_handler_seconds",
                        "Handler latency in seconds, per listening endpoint",
                        metrics::Registry::Type::Histogram, {{"endpoint", counters.endpoint}})) {
            sample->observe(handler_seconds, context);
        }

        MethodHandles* method_handles = find_method(handles, service, method);
        if (method_handles == nullptr) {
            if (handles.methods.size() >= SERVER_MAX_METHOD_METRIC_COUNT) {
                TINYRPC_LOG_WARN("per method metric cardinality is capped at %zu entries",
                                 SERVER_MAX_METHOD_METRIC_COUNT);
                return;
            }
            handles.methods.push_back(MethodHandles{std::string(service), std::string(method)});
            method_handles = &handles.methods.back();
            resolve(*registry, method_handles->requests, "tinyrpc_rpc_method_requests_total",
                    "Unary RPC requests by service and method", metrics::Registry::Type::Counter,
                    {{"service", method_handles->service}, {"method", method_handles->method}});
            resolve(*registry, method_handles->latency, "tinyrpc_rpc_handler_seconds",
                    "Handler latency in seconds", metrics::Registry::Type::Histogram,
                    {{"service", method_handles->service}, {"method", method_handles->method}});
        }
        if (method_handles->requests != nullptr) {
            method_handles->requests->add();
        }
        if (method_handles->latency != nullptr) {
            method_handles->latency->observe(handler_seconds, context);
        }
    }

    // A stream is admitted: it counts as live from here, and the gauge is what an operator
    // watches when a service holds more conversations than it should.
    void note_stream_start(EndpointCounters& counters) {
        const std::uint64_t active =
            counters.active_streams.fetch_add(1, std::memory_order_relaxed) + 1;
        metrics::Registry* registry = metrics_.load(std::memory_order_acquire);
        if (registry == nullptr) {
            return;
        }
        MetricHandles& handles = handles_for(counters, registry);
        if (MetricSeries* sample =
                resolve(*registry, handles.streams, "tinyrpc_rpc_active_streams",
                        "Streams open right now, per listening endpoint",
                        metrics::Registry::Type::Gauge, {{"endpoint", counters.endpoint}})) {
            sample->set(static_cast<double>(active));
        }
    }

    // A stream is over. The duration is the handler's, from admission to the last END, and
    // the message counts are added in bulk: incrementing a labelled counter per message
    // would put a mutex on every frame of a stream for a number nobody scrapes that often.
    void note_stream_end(EndpointCounters& counters, const ServerStream::State& state) {
        const double seconds = std::chrono::duration<double>(Clock::now() - state.started).count();
        const std::uint64_t active =
            counters.active_streams.fetch_sub(1, std::memory_order_relaxed) - 1;
        metrics::Registry* registry = metrics_.load(std::memory_order_acquire);
        if (registry == nullptr) {
            return;
        }
        MetricHandles& handles = handles_for(counters, registry);
        if (MetricSeries* sample =
                resolve(*registry, handles.streams, "tinyrpc_rpc_active_streams",
                        "Streams open right now, per listening endpoint",
                        metrics::Registry::Type::Gauge, {{"endpoint", counters.endpoint}})) {
            sample->set(static_cast<double>(active));
        }
        if (MetricSeries* sample =
                resolve(*registry, handles.stream_latency, "tinyrpc_rpc_stream_seconds",
                        "Stream duration in seconds, per listening endpoint",
                        metrics::Registry::Type::Histogram, {{"endpoint", counters.endpoint}})) {
            sample->observe(seconds);
        }

        MethodHandles* method_handles = find_method(handles, state.service, state.method);
        if (method_handles == nullptr) {
            if (handles.methods.size() >= SERVER_MAX_METHOD_METRIC_COUNT) {
                TINYRPC_LOG_WARN("per method metric cardinality is capped at %zu entries",
                                 SERVER_MAX_METHOD_METRIC_COUNT);
                return;
            }
            handles.methods.push_back(MethodHandles{state.service, state.method});
            method_handles = &handles.methods.back();
            resolve(*registry, method_handles->stream_latency, "tinyrpc_rpc_stream_seconds",
                    "Stream duration in seconds", metrics::Registry::Type::Histogram,
                    {{"service", method_handles->service}, {"method", method_handles->method}});
            resolve(*registry, method_handles->messages_in, "tinyrpc_rpc_stream_messages_total",
                    "Stream messages carried", metrics::Registry::Type::Counter,
                    {{"service", method_handles->service},
                     {"method", method_handles->method},
                     {"direction", "in"}});
            resolve(*registry, method_handles->messages_out, "tinyrpc_rpc_stream_messages_total",
                    "Stream messages carried", metrics::Registry::Type::Counter,
                    {{"service", method_handles->service},
                     {"method", method_handles->method},
                     {"direction", "out"}});
        }
        if (method_handles->stream_latency != nullptr) {
            method_handles->stream_latency->observe(seconds);
        }
        if (method_handles->messages_in != nullptr) {
            method_handles->messages_in->add(state.messages_in);
        }
        if (method_handles->messages_out != nullptr) {
            method_handles->messages_out->add(state.messages_out);
        }
    }

    // One audit line per stream, written when it ends. Admission is already audited: the
    // audit link in the chain records the stream's open the same way it records a call, so
    // a refused stream leaves a line even if it never reaches a handler. This one adds what
    // only the stream knows -- how long it ran, how much it carried, and how it ended.
    void note_stream_audit(const ServerStream::State& state) {
        std::shared_ptr<audit::Sink> sink;
        {
            std::lock_guard<std::mutex> lock(stream_audit_mutex_);
            sink = stream_audit_;
        }
        if (sink == nullptr || !*sink) {
            return;
        }
        const double seconds = std::chrono::duration<double>(Clock::now() - state.started).count();
        audit::Record record;
        record.service = state.service;
        record.method = state.method;
        record.caller = state.caller;
        record.scope = state.scope;
        record.connection_id = state.connection_id;
        record.request_id = state.request_id;
        record.outcome = state.failure;
        record.detail =
            "duration_ms=" + std::to_string(static_cast<std::uint64_t>(seconds * 1000.0)) +
            " msgs_in=" + std::to_string(state.messages_in) +
            " msgs_out=" + std::to_string(state.messages_out);
        (*sink)(record);
    }

    // The exemplar ids of one request, empty when the sampler dropped its span: an exemplar
    // naming a span nobody exported opens an empty trace, which costs an operator more time
    // than having no link at all.
    static metrics::TraceContext exemplar_context(const trace::Span& span) {
        metrics::TraceContext context;
        if (span.sampled()) {
            context.trace_id = span.trace_id();
            context.span_id = span.span_id();
        }
        return context;
    }

    // Reactor thread: how long an async request waited for a worker. Kept apart
    // from the handler histograms so a saturated pool reads as queueing rather
    // than as slow handlers, and labelled by endpoint only to bound cardinality
    // the same way the endpoint latency is.
    void note_queue(EndpointCounters& counters, double queue_seconds, const trace::Span& span) {
        metrics::Registry* registry = metrics_.load(std::memory_order_acquire);
        if (registry == nullptr) {
            return;
        }
        const metrics::TraceContext context = exemplar_context(span);
        MetricHandles& handles = handles_for(counters, registry);
        if (MetricSeries* sample =
                resolve(*registry, handles.queue, "tinyrpc_rpc_queue_seconds",
                        "Time an async request waited for a worker, per listening endpoint",
                        metrics::Registry::Type::Histogram, {{"endpoint", counters.endpoint}})) {
            sample->observe(queue_seconds, context);
        }
    }

    static MethodHandles* find_method(MetricHandles& handles, std::string_view service,
                                      std::string_view method) {
        for (MethodHandles& entry : handles.methods) {
            if (entry.service.size() != service.size() || entry.method.size() != method.size()) {
                continue;
            }
            if (std::memcmp(entry.service.data(), service.data(), service.size()) == 0 &&
                std::memcmp(entry.method.data(), method.data(), method.size()) == 0) {
                return &entry;
            }
        }
        return nullptr;
    }

    static std::string_view status_label(codec::RpcStatus status) noexcept {
        switch (status) {
            case codec::RpcStatus::OK:
                return "ok";
            case codec::RpcStatus::INVALID_REQUEST:
                return "invalid_request";
            case codec::RpcStatus::SERVICE_NOT_FOUND:
                return "service_not_found";
            case codec::RpcStatus::METHOD_NOT_FOUND:
                return "method_not_found";
            case codec::RpcStatus::DEADLINE_EXCEEDED:
                return "deadline_exceeded";
            case codec::RpcStatus::OVERLOADED:
                return "overloaded";
            case codec::RpcStatus::INTERNAL_ERROR:
                return "internal_error";
            case codec::RpcStatus::NOT_SUPPORTED:
                return "not_supported";
            case codec::RpcStatus::CANCELLED:
                return "cancelled";
            case codec::RpcStatus::UNAUTHENTICATED:
                return "unauthenticated";
            case codec::RpcStatus::PERMISSION_DENIED:
                return "permission_denied";
            case codec::RpcStatus::RESOURCE_EXHAUSTED:
                return "resource_exhausted";
        }
        return "unknown";
    }

    std::uint32_t total_inflight() const noexcept {
        std::uint32_t total = 0;
        for (const Endpoint& endpoint : endpoints_) {
            if (endpoint.counters != nullptr) {
                total += endpoint.counters->inflight.load(std::memory_order_relaxed);
            }
        }
        return total;
    }

    struct Endpoint {
        std::unique_ptr<DefaultReactor> owned;
        Reactor* reactor = nullptr;
        std::unique_ptr<EndpointCounters> counters;
        std::shared_ptr<ConnectionManager> manager;
    };

    // One published service. Exactly one of the two handlers is set: a service
    // is either synchronous on the reactor thread or asynchronous on the pool.
    struct ServiceEntry {
        std::string name;
        std::shared_ptr<Handler> handler;
        // Set instead of `handler` when the service was registered in place. The reply path
        // prefers it: the generated encoder then writes into a buffer the connection already
        // holds, and that scratch keeps its capacity between requests.
        std::shared_ptr<InPlaceHandler> in_place_handler;
        std::shared_ptr<AsyncHandler> async_handler;
        std::shared_ptr<StreamHandler> stream_handler;
    };
    using ServiceTable = std::vector<ServiceEntry>;

    const ServiceEntry* find_entry(std::string_view service) const noexcept {
        const ServiceTable* table = handlers_ptr_.load(std::memory_order_acquire);
        if (table == nullptr) {
            return nullptr;
        }
        for (const ServiceEntry& entry : *table) {
            if (entry.name.size() == service.size() &&
                std::memcmp(entry.name.data(), service.data(), service.size()) == 0) {
                return &entry;
            }
        }
        return nullptr;
    }

    // Shared body of the two registration entry points. The table is published
    // only after every check passed, so a rejected registration leaves the
    // visible service set untouched.
    Expected<void> publish_service(std::string name, std::shared_ptr<Handler> handler,
                                   std::shared_ptr<AsyncHandler> async_handler, const char* kind,
                                   std::shared_ptr<StreamHandler> stream_handler = nullptr,
                                   std::shared_ptr<InPlaceHandler> in_place_handler = nullptr) {
        if (name.empty() || name.size() > RPC_MAX_SERVICE_NAME_LENGTH) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        std::lock_guard<std::mutex> lock(handlers_mutex_);
        const ServiceTable* current = handlers_ptr_.load(std::memory_order_relaxed);
        if (current != nullptr) {
            if (current->size() >= SERVER_MAX_SERVICE_COUNT) {
                TINYRPC_LOG_ERROR("service count exceeds %zu", SERVER_MAX_SERVICE_COUNT);
                return ErrorCode::LIMIT_EXCEEDED;
            }
            for (const ServiceEntry& entry : *current) {
                if (entry.name == name) {
                    TINYRPC_LOG_WARN("service %s is already registered", entry.name.c_str());
                    return ErrorCode::ALREADY_EXISTS;
                }
            }
        }
        // Publish a new immutable table. Readers never take a lock: they load
        // the pointer and scan the (tiny) vector. Retired tables are kept
        // alive until destruction so a reader that raced the swap stays valid.
        auto next = std::make_shared<ServiceTable>();
        if (current != nullptr) {
            *next = *current;
            retired_.push_back(handlers_owner_);
        }
        next->push_back(ServiceEntry{name, std::move(handler), std::move(in_place_handler),
                                     std::move(async_handler), std::move(stream_handler)});
        TINYRPC_LOG_INFO("registered %s service %s", kind, name.c_str());
        handlers_owner_ = std::move(next);
        handlers_ptr_.store(handlers_owner_.get(), std::memory_order_release);
        return make_ok();
    }

    // The endpoint label is the "ip:port" the listener answers on. Every reactor
    // shares that one listener, so all endpoints carry the same value; it is only
    // known once the port is bound, which is why it is set from start() rather
    // than from the constructor. Clearing the handle cache makes a restart on a
    // different port re-resolve its series instead of recording into the series
    // of the address it used to serve.
    void set_endpoint_labels(std::string_view ip, std::uint16_t port) {
        std::string label(ip);
        label += ':';
        label += std::to_string(port);
        for (Endpoint& endpoint : endpoints_) {
            if (endpoint.counters == nullptr) {
                continue;
            }
            endpoint.counters->endpoint = label;
            endpoint.counters->metrics = MetricHandles{};
        }
    }

    // Undoes start_shared() for the reactors that came up before a failure, so
    // a failed start() leaves no idle timer and no half published port behind.
    void rollback_start(std::size_t started_endpoints) noexcept {
        port_ = 0;
        for (std::size_t index = 0; index < started_endpoints; ++index) {
            endpoints_[index].manager->stop();
        }
    }

    // Where the next accepted connection lands.
    //
    // Round robin is the default because it needs no reading of every endpoint's state and
    // gives a deterministic, reproducible spread. With accept_weighted set, the endpoint
    // with the smallest cost wins instead: connections plus
    // RPC_ACCEPT_STREAM_WEIGHT * live streams. A stream moves bytes for its whole duration
    // and keeps state on both sides, so counting it as one connection would let the
    // endpoint that hosts the long lived streams keep taking new peers at the same rate as
    // an idle one.
    //
    // A tie falls back to the round robin cursor, so two endpoints with equal cost are still
    // filled alternately and the decision stays reproducible on a quiet server. Weighting
    // only decides where a new connection goes: a connection already adopted is never moved,
    // because moving it would mean draining and re-shaking its state.
    //
    // The score based pick is also what shadow mode reports: it takes the same cursor,
    // compares the two answers and keeps the round robin one, so an operator can read how far
    // a pool is from wanting weighting before switching it on. Both non default modes read the
    // scores once per accept; the default path never touches them.
    std::size_t next_endpoint() {
        if (accept_mode_ == AcceptMode::ROUND_ROBIN) {
            return accept_dispatcher_.next();
        }
        // The cursor is taken once and also breaks ties, so endpoints of equal cost are
        // filled in turn instead of the lowest index winning every time.
        const std::size_t cursor = accept_dispatcher_.next();
        // Fixed stack storage: the endpoint count is already bounded by
        // SERVER_MAX_ENDPOINT_COUNT, so accept does not allocate per connection.
        std::array<std::uint64_t, SERVER_MAX_ENDPOINT_COUNT> costs{};
        for (std::size_t index = 0; index < endpoints_.size(); ++index) {
            costs[index] = endpoint_score(index);
        }
        const net::internal::AcceptPlacement placement = net::internal::place_connection(
            costs.data(), cursor, endpoints_.size(), accept_mode_ == AcceptMode::WEIGHTED);
        note_accept_placement(placement.agrees);
        return placement.reactor;
    }

    // Counts one accept where the scored placement was known. Only the accept thread writes
    // these, so a relaxed read-modify-write avoids the exclusive monitor that a contended
    // fetch_add would need on aarch64; the scrape reads them the same way.
    void note_accept_placement(bool agrees) noexcept {
        bump(accept_comparisons_);
        if (!agrees) {
            bump(accept_divergences_);
        }
    }

    std::uint64_t endpoint_score(std::size_t index) const {
        const std::uint64_t connections = endpoints_[index].manager->connection_count();
        const std::uint64_t streams =
            endpoints_[index].counters != nullptr
                ? endpoints_[index].counters->active_streams.load(std::memory_order_relaxed)
                : 0;
        return connections + static_cast<std::uint64_t>(RPC_ACCEPT_STREAM_WEIGHT) * streams;
    }

    // Runs on the first reactor: accepts every pending peer and hands it to the
    // next reactor in turn.
    bool accept_round_robin() {
        for (;;) {
            FdGuard accepted;
            const IoResult result = acceptor_->io_driver().accept(acceptor_->fd(), accepted);
            if (!result.ok() || !accepted.valid()) {
                if (result.would_block() || result.interrupted()) {
                    return true;
                }
                TINYRPC_LOG_WARN("accept failed: status=%u", static_cast<unsigned>(result.status));
                return true;
            }
            const std::size_t target = next_endpoint();
            if (target == 0) {
                const Expected<void> adopted = endpoints_[0].manager->adopt(std::move(accepted));
                if (!adopted.has_value()) {
                    TINYRPC_LOG_WARN("round robin dispatch rejected a connection on reactor 0: %s",
                                     std::string(tinyrpc::to_string(adopted.error())).c_str());
                }
                continue;
            }
            // The posted task may never run if the reactor stops first, and it
            // runs on another thread, so both the fd and the manager are held
            // through shared ownership rather than a bare pointer.
            std::shared_ptr<ConnectionManager> manager = endpoints_[target].manager;
            auto socket = std::make_shared<FdGuard>(accepted.release());
            endpoints_[target].reactor->post([manager, socket] {
                const Expected<void> adopted = manager->adopt(std::move(*socket));
                if (!adopted.has_value()) {
                    // A peer that is dropped here has already completed the
                    // handshake, so the rejection has to be visible.
                    TINYRPC_LOG_WARN("round robin dispatch rejected a connection: %s",
                                     std::string(tinyrpc::to_string(adopted.error())).c_str());
                }
            });
        }
    }

    // A PING is answered on the reactor thread: it allocates no worker task,
    // takes no in-flight slot and is not counted as a request, so a client can
    // negotiate without moving the request metrics. The answer always carries
    // this build's own range, which is what lets a peer that shares no version
    // report what is supported instead of guessing at a closed socket.
    //
    // An accepted offer is also remembered on the connection: the version is the
    // top of the overlap, and every later frame on this socket is checked against
    // it. The connection stays open on a rejected offer: the answer has to leave the
    // socket first, and the peer is the one that decides to hang up.
    bool handle_ping(Connection& connection, const codec::Frame& frame) {
        constexpr codec::ProtocolVersionRange local{RPC_PROTOCOL_VERSION_MIN,
                                                    RPC_PROTOCOL_VERSION_MAX};
        codec::RpcStatus status = codec::RpcStatus::OK;
        const Expected<codec::Negotiation> offer = codec::decode_negotiation(frame.payload);
        if (!offer) {
            status = codec::RpcStatus::INVALID_REQUEST;
            TINYRPC_LOG_WARN("connection id=%llu sent a ping without a usable version range",
                             connection.id());
        } else if (!codec::ranges_overlap(offer->range, local)) {
            status = codec::RpcStatus::NOT_SUPPORTED;
            TINYRPC_LOG_WARN("connection id=%llu speaks protocol %u..%u, this server %u..%u",
                             connection.id(), offer->range.min, offer->range.max, local.min,
                             local.max);
        }

        // The answer's feature bits are this build's own, not a copy of the offer: the
        // client learns what it may send from them, and a server without a compressor
        // advertises none, so the client keeps sending plain payloads.
        codec::Negotiation answer_negotiation;
        answer_negotiation.range = local;
        answer_negotiation.features =
            (options_.compressor == nullptr ? 0U : options_.compressor->feature()) |
            RPC_FEATURE_STREAM_WINDOW;
        std::uint8_t answer[RPC_PING_PAYLOAD_SIZE];
        codec::encode_negotiation(answer_negotiation, answer);
        codec::FrameHeader header;
        header.type = codec::MessageType::PING;
        header.status = status;
        header.request_id = frame.header.request_id;
        const Expected<void> sent = connection.send_frame(header, BufferView{}, BufferView{},
                                                          BufferView(answer, sizeof(answer)));
        if (!sent) {
            TINYRPC_LOG_WARN("cannot answer the ping of connection id=%llu: %s", connection.id(),
                             std::string(tinyrpc::to_string(sent.error())).c_str());
            return false;
        }
        if (status == codec::RpcStatus::OK) {
            connection.set_negotiated_version(codec::negotiated_version(offer->range, local));
            // Kept even when this server has no compressor: the bits describe the peer,
            // and a later renegotiation replaces them.
            connection.set_peer_features(offer->features);
        }
        return true;
    }

    // A cancel names a request the caller stopped waiting for, and is answered with
    // silence: the reply it asks us not to send is the entire point, and the connection
    // stays open for the calls that are still waiting on it.
    // A cancel names an id and nothing else, so it reaches both kinds of work the id can
    // belong to: a request running off the reactor, or a stream parked in a handler. The
    // unary table is consulted first because that call is the shorter lived of the two.
    bool handle_cancel(Connection& connection, const codec::Frame& frame, Endpoint& endpoint) {
        if (cancel_inflight(endpoint.manager.get(), connection, frame.header.request_id)) {
            TINYRPC_LOG_DEBUG("connection id=%llu cancelled request id=%llu", connection.id(),
                              frame.header.request_id);
        } else if (drop_stream(connection.id(), frame.header.request_id,
                               ErrorCode::RPC_CANCELLED)) {
            TINYRPC_LOG_DEBUG("connection id=%llu cancelled stream id=%llu", connection.id(),
                              frame.header.request_id);
        }
        return true;
    }

    // Reactor thread: opens a stream. What it does not do is run the handler, so a stream
    // whose handler blocks costs a worker slot and not the reactor's attention.
    bool handle_stream_start(Connection& connection, const Endpoint& endpoint,
                             const codec::Frame& frame) {
        EndpointCounters& counters = *endpoint.counters;
        const std::uint64_t request_id = frame.header.request_id;
        if (draining_.load(std::memory_order_acquire)) {
            note_failure(counters);
            return send_stream_end(connection, request_id, codec::RpcStatus::OVERLOADED);
        }
        // Same rule as a unary call: a stream whose deadline passed before it opened is
        // closed instead of started, because nobody is left to read it.
        const codec::RpcStatus deadline_verdict = expired_deadline(frame.metadata);
        if (deadline_verdict != codec::RpcStatus::OK) {
            note_failure(counters);
            return send_stream_end(connection, request_id, deadline_verdict);
        }
        const std::string_view service_name = frame.service_name.as_string_view();
        const ServiceEntry* entry = find_entry(service_name);
        if (entry == nullptr) {
            note_failure(counters);
            TINYRPC_LOG_WARN("stream id=%llu references unknown service %.*s", request_id,
                             static_cast<int>(service_name.size()), service_name.data());
            return send_stream_end(connection, request_id, codec::RpcStatus::SERVICE_NOT_FOUND);
        }
        if (entry->stream_handler == nullptr) {
            note_failure(counters);
            TINYRPC_LOG_WARN("stream id=%llu names %.*s, which is not a streaming service",
                             request_id, static_cast<int>(service_name.size()),
                             service_name.data());
            return send_stream_end(connection, request_id, codec::RpcStatus::METHOD_NOT_FOUND);
        }
        // The chain runs for a stream exactly as it does for a call, on a copy of the
        // metadata, and its verdict is admission rather than completion: auth, scope and
        // the peer limit all decide before a worker slot is spent on a conversation that
        // may last minutes. Without this a stream would be the one path around the chain.
        codec::FrameMetadata chain_metadata = frame.metadata;
        CallContext call(service_name, frame.method_name.as_string_view(), chain_metadata,
                         frame.payload);
        call.connection_id = connection.id();
        call.request_id = request_id;
        call.peer = connection.peer_address();
        const Expected<Buffer> admitted = except_guard(
            [&]() {
                return interceptors_.invoke_deferred(call, [&]() -> Expected<Buffer> {
                    // Admission only: the stream is registered and dispatched after the chain
                    // has decided, and the completion hooks travel with the stream state.
                    return Buffer{};
                });
            },
            [&](const char* what) {
                TINYRPC_LOG_ERROR("stream id=%llu %.*s.%.*s threw: %s%s", request_id,
                                  static_cast<int>(service_name.size()), service_name.data(),
                                  static_cast<int>(frame.method_name.size()),
                                  frame.method_name.data(),
                                  what != nullptr ? what : "unknown exception",
                                  codec::trace_log_fields(frame.metadata).c_str());
            });
        if (!admitted) {
            run_completion_hooks(call.take_completion_hooks(), admitted);
            note_failure(counters);
            TINYRPC_LOG_WARN("stream id=%llu %.*s.%.*s refused: %s", request_id,
                             static_cast<int>(service_name.size()), service_name.data(),
                             static_cast<int>(frame.method_name.size()), frame.method_name.data(),
                             std::string(tinyrpc::to_string(admitted.error())).c_str());
            return send_stream_end(connection, request_id, codec::to_rpc_status(admitted.error()));
        }

        auto state = std::make_shared<ServerStream::State>();
        state->service.assign(service_name);
        state->method.assign(frame.method_name.as_string_view());
        state->trace_fields = codec::trace_log_fields(frame.metadata);
        state->request_id = request_id;
        state->connection_id = connection.id();
        state->manager = endpoint.manager;
        state->reactor = endpoint.reactor;
        state->started = Clock::now();
        // Every exit shares one settlement, so the timer, the hooks, the metrics and
        // the registry entry are each accounted once however the stream ends.
        state->settle = [weak_core = weak_from_this(), counters_ptr = &counters,
                         weak_state = std::weak_ptr<ServerStream::State>(state)](ErrorCode error) {
            const std::shared_ptr<RpcServerCore> core = weak_core.lock();
            const std::shared_ptr<ServerStream::State> active = weak_state.lock();
            if (core == nullptr || active == nullptr) {
                return;
            }
            core->settle_stream(active, error, counters_ptr);
        };
        // Both facts belong to the connection and are read here once, because the stream's
        // sender runs on a worker thread that must not touch the connection.
        state->peer_features = connection.peer_features();
        state->flow_controlled = (connection.peer_features() & RPC_FEATURE_STREAM_WINDOW) != 0U;
        state->compressor = options_.compressor;
        state->window_stalls = &window_stalls_;
        // Read once, here: the attributes live in a context that dies with this frame,
        // while the audit line is written when the stream ends.
        if (const auto identity = call.attributes.find(std::string(kCallerIdentityAttribute));
            identity != call.attributes.end()) {
            state->caller = identity->second;
        }
        if (const auto scope = call.attributes.find(std::string(kCallerScopeAttribute));
            scope != call.attributes.end()) {
            state->scope = scope->second;
        }
        // A START may carry the first message, which saves a round trip for the common
        // case of a request that streams its answer. It enters the queue like any other
        // message so the handler never has to know where it came from.
        if (frame.payload.size() > 0) {
            state->bytes_in = frame.payload.size();
            state->incoming.emplace_back(frame.payload);
        }
        switch (register_stream(state)) {
            case StreamRegistration::admitted:
                break;
            case StreamRegistration::duplicate: {
                note_failure(counters);
                const Expected<Buffer> refused(ErrorCode::ALREADY_EXISTS);
                run_completion_hooks(call.take_completion_hooks(), refused);
                TINYRPC_LOG_WARN("connection id=%llu opened stream id=%llu, which is already open",
                                 connection.id(), request_id);
                // Nothing is answered: an END would name an id that still has a live
                // stream on it, and a peer that crossed a retry with its own START is
                // better served by the stream that is already running.
                return true;
            }
            case StreamRegistration::over_limit: {
                note_failure(counters);
                const Expected<Buffer> refused(ErrorCode::RESOURCE_EXHAUSTED);
                run_completion_hooks(call.take_completion_hooks(), refused);
                TINYRPC_LOG_WARN("connection id=%llu is at its stream limit of %zu",
                                 connection.id(), RPC_STREAM_MAX_PER_CONNECTION);
                return send_stream_end(connection, request_id,
                                       codec::RpcStatus::RESOURCE_EXHAUSTED);
            }
            case StreamRegistration::closed: {
                // The server started shutting down while this START was being admitted. The
                // handler is not dispatched: nothing would ever fail a stream the sweep has
                // already passed, and a parked handler is exactly what the sweep is for.
                note_failure(counters);
                const Expected<Buffer> refused(ErrorCode::OVERLOADED);
                run_completion_hooks(call.take_completion_hooks(), refused);
                TINYRPC_LOG_DEBUG("connection id=%llu opened stream id=%llu during shutdown",
                                  connection.id(), request_id);
                return send_stream_end(connection, request_id, codec::RpcStatus::OVERLOADED);
            }
        }
        state->completion_hooks = call.take_completion_hooks();
        note_request(counters);
        note_stream_start(counters);
        const std::uint32_t delay_ms = frame.metadata.deadline_unix_ms.has_value()
                                           ? deadline_delay_ms(*frame.metadata.deadline_unix_ms)
                                           : RPC_STREAM_DEFAULT_DEADLINE_MS;
        // The id is kept, because a stream that ends before its deadline has to be able
        // to cancel this. A timer left armed would later reach drop_stream with an id the
        // peer is free to reuse for its next stream on the same connection, and end that
        // stream instead.
        auto deadline_timer = std::make_shared<std::uint64_t>(0);
        *deadline_timer = endpoint.manager->schedule_timer(
            delay_ms, [weak_core = weak_from_this(), deadline_timer,
                       weak_state = std::weak_ptr<ServerStream::State>(state)]() {
                // The wheel has already consumed this handle, so clear it: the
                // settlement that follows must not cancel a fired id.
                *deadline_timer = 0;
                const std::shared_ptr<RpcServerCore> core = weak_core.lock();
                const std::shared_ptr<ServerStream::State> active = weak_state.lock();
                if (core == nullptr || active == nullptr) {
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(active->mutex);
                    if (active->settled) {
                        return;
                    }
                }
                (void)core->drop_stream(active->connection_id, active->request_id,
                                        ErrorCode::DEADLINE_EXCEEDED);
            });
        state->deadline_timer = deadline_timer;
        dispatch_stream(state, entry->stream_handler);
        return true;
    }

    // Reactor thread: one message of an open stream, queued for the handler that is
    // waiting for it.
    bool handle_stream_message(Connection& connection, const codec::Frame& frame) {
        const std::shared_ptr<ServerStream::State> state =
            find_stream(connection.id(), frame.header.request_id);
        if (state == nullptr) {
            // A message for a stream that is already over is what a peer that crossed with
            // a cancel looks like. Dropped rather than treated as a protocol error: one
            // stream's race must not take the other streams on that connection with it.
            TINYRPC_LOG_DEBUG("connection id=%llu sent a message for unknown stream id=%llu",
                              connection.id(), frame.header.request_id);
            return true;
        }
        const std::size_t size = frame.payload.size();
        bool over_budget = false;
        bool over_queue = false;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->failure != ErrorCode::OK || state->finished || state->input_closed) {
                return true;
            }
            over_budget = state->bytes_in + size > RPC_STREAM_MAX_TOTAL_BYTES;
            over_queue = state->incoming.size() >= RPC_STREAM_BUFFERED_MESSAGES;
            if (!over_budget && !over_queue) {
                state->bytes_in += size;
                ++state->messages_in;
                state->incoming.emplace_back(frame.payload);
            }
        }
        if (over_budget) {
            if (stream_budget_log_.admit()) {
                TINYRPC_LOG_WARN("stream id=%llu went over its %zu byte budget",
                                 frame.header.request_id, RPC_STREAM_MAX_TOTAL_BYTES);
            }
            (void)drop_stream(connection.id(), frame.header.request_id,
                              ErrorCode::RESOURCE_EXHAUSTED);
            return true;
        }
        if (over_queue) {
            // The queue limit is what is left of backpressure for a peer that does not
            // honour the window, and the bound for one that does but is far enough behind
            // to have filled the queue anyway: such a stream is cancelled instead of
            // growing a queue without a limit.
            if (stream_backlog_log_.admit()) {
                TINYRPC_LOG_WARN("stream id=%llu is more than %zu messages behind",
                                 frame.header.request_id, RPC_STREAM_BUFFERED_MESSAGES);
            }
            (void)drop_stream(connection.id(), frame.header.request_id,
                              ErrorCode::RESOURCE_EXHAUSTED);
            return true;
        }
        state->ready.notify_one();
        return true;
    }

    // Reactor thread: the peer read this much and is ready for more. The credit goes into
    // the stream and the sender waiting on it wakes up, which is the whole mechanism.
    bool handle_stream_window_update(Connection& connection, const codec::Frame& frame) {
        const std::shared_ptr<ServerStream::State> state =
            find_stream(connection.id(), frame.header.request_id);
        if (state == nullptr) {
            TINYRPC_LOG_DEBUG("connection id=%llu updated the window of unknown stream id=%llu",
                              connection.id(), frame.header.request_id);
            return true;
        }
        const std::uint32_t credit = codec::decode_window_update(frame.payload);
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->credit_out += credit;
        }
        state->ready.notify_all();
        return true;
    }

    // Reactor thread: the peer will send no more messages. The stream stays open, because
    // the handler may still have answers to write for what it already read.
    bool handle_stream_end(Connection& connection, const codec::Frame& frame) {
        const std::shared_ptr<ServerStream::State> state =
            find_stream(connection.id(), frame.header.request_id);
        if (state == nullptr) {
            TINYRPC_LOG_DEBUG("connection id=%llu ended unknown stream id=%llu", connection.id(),
                              frame.header.request_id);
            return true;
        }
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->input_closed = true;
        }
        state->ready.notify_all();
        return true;
    }

    // Writes a STREAM_END. Reactor thread only, and the only place that spells the frame
    // out, so every exit from a stream looks the same to the peer.
    bool send_stream_end(Connection& connection, std::uint64_t request_id,
                         codec::RpcStatus status) {
        codec::FrameHeader header;
        header.type = codec::MessageType::STREAM_END;
        header.status = status;
        header.request_id = request_id;
        const Buffer empty;
        return connection.send_frame(header, BufferView{}, BufferView{}, empty.view()).has_value();
    }

    std::shared_ptr<ServerStream::State> find_stream(std::uint64_t connection_id,
                                                     std::uint64_t request_id) const {
        std::lock_guard<std::mutex> lock(streams_mutex_);
        const auto connection = streams_.find(connection_id);
        if (connection == streams_.end()) {
            return nullptr;
        }
        const auto stream = connection->second.find(request_id);
        return stream == connection->second.end() ? nullptr : stream->second;
    }

    enum class StreamRegistration { admitted, duplicate, over_limit, closed };

    // Adds a stream to the registry, unless the connection already holds its share, already
    // holds this id, or the registry has been closed for a shutdown. The cap is per
    // connection, so one peer cannot fill the registry on its own. An id that is already
    // open is refused instead of replaced: replacing it would drop the stream that owns the
    // id and leave its handler running with nothing left to answer.
    //
    // The closed check happens under the same lock as the insert, which is what makes it
    // worth anything: the sweep that closes the registry and the insert below are ordered
    // by streams_mutex_, so a stream is either swept or never admitted, and no handler is
    // dispatched for a stream the shutdown has already forgotten.
    StreamRegistration register_stream(const std::shared_ptr<ServerStream::State>& state) {
        std::lock_guard<std::mutex> lock(streams_mutex_);
        if (streams_closed_) {
            return StreamRegistration::closed;
        }
        auto& per_connection = streams_[state->connection_id];
        if (per_connection.find(state->request_id) != per_connection.end()) {
            return StreamRegistration::duplicate;
        }
        if (per_connection.size() >= RPC_STREAM_MAX_PER_CONNECTION) {
            if (per_connection.empty()) {
                streams_.erase(state->connection_id);
            }
            return StreamRegistration::over_limit;
        }
        per_connection[state->request_id] = state;
        return StreamRegistration::admitted;
    }

    // Removes a stream from the registry and ends it, telling the peer `error`. Any thread:
    // the state carries its own mutex and the END frame is posted to the reactor. Returns
    // false when the stream was already gone, which is what a second cancel finds.
    bool drop_stream(std::uint64_t connection_id, std::uint64_t request_id, ErrorCode error) {
        std::shared_ptr<ServerStream::State> state;
        {
            std::lock_guard<std::mutex> lock(streams_mutex_);
            const auto connection = streams_.find(connection_id);
            if (connection == streams_.end()) {
                return false;
            }
            const auto stream = connection->second.find(request_id);
            if (stream == connection->second.end()) {
                return false;
            }
            state = stream->second;
            connection->second.erase(stream);
            if (connection->second.empty()) {
                streams_.erase(connection);
            }
        }
        fail_stream(state, error);
        return true;
    }

    // Forgets a stream without ending it, for the case where the handler already wrote its
    // own END. Kept apart from drop_stream so "the answer is written" and "the answer is
    // this error" cannot be confused.
    void forget_stream(std::uint64_t connection_id, std::uint64_t request_id) {
        std::lock_guard<std::mutex> lock(streams_mutex_);
        const auto connection = streams_.find(connection_id);
        if (connection == streams_.end()) {
            return;
        }
        connection->second.erase(request_id);
        if (connection->second.empty()) {
            streams_.erase(connection);
        }
    }

    // The counterpart of forget_stream for a stream that was handed over by a transport.
    void forget_handed_over(const std::shared_ptr<ServerStream::State>& state) {
        std::lock_guard<std::mutex> lock(streams_mutex_);
        const auto found = std::find(handed_over_.begin(), handed_over_.end(), state);
        if (found != handed_over_.end()) {
            handed_over_.erase(found);
        }
    }

    // Ends every stream, which is what shutdown needs: a handler parked in recv() would
    // otherwise keep the worker pool from being joined until the stream's own deadline.
    // The registry is closed in the same critical section, so a START that was already in
    // flight when the sweep ran is refused by register_stream() instead of being added to
    // the table this function has just emptied.
    void cancel_all_streams() {
        std::vector<std::shared_ptr<ServerStream::State>> doomed;
        {
            std::lock_guard<std::mutex> lock(streams_mutex_);
            streams_closed_ = true;
            for (auto& connection : streams_) {
                for (auto& entry : connection.second) {
                    doomed.push_back(std::move(entry.second));
                }
            }
            streams_.clear();
            for (const auto& state : handed_over_) {
                doomed.push_back(state);
            }
            handed_over_.clear();
        }
        for (const std::shared_ptr<ServerStream::State>& state : doomed) {
            fail_stream(state, ErrorCode::RPC_CANCELLED);
        }
    }

    // Releases everything a vanished connection held. Wired as the connection manager's
    // close hook: without it a stream whose peer dropped would keep its slot until the
    // deadline, and a client that reconnects in a loop could pile them up.
    void drop_connection_streams(std::uint64_t connection_id) {
        std::vector<std::shared_ptr<ServerStream::State>> doomed;
        {
            std::lock_guard<std::mutex> lock(streams_mutex_);
            const auto connection = streams_.find(connection_id);
            if (connection == streams_.end()) {
                return;
            }
            for (auto& entry : connection->second) {
                doomed.push_back(std::move(entry.second));
            }
            streams_.erase(connection);
        }
        for (const std::shared_ptr<ServerStream::State>& state : doomed) {
            fail_stream(state, ErrorCode::CONNECTION_CLOSED);
        }
    }

    // The single settlement of a stream: cancel its deadline timer on the reactor
    // that armed it, run its completion hooks, record its metrics and audit line, and
    // drop its registry entry. Every exit shares it and the first one wins, so a
    // cancelled stream is not counted again when its handler finally returns.
    void settle_stream(const std::shared_ptr<ServerStream::State>& state, ErrorCode error,
                       EndpointCounters* counters) {
        std::vector<CompletionHook> hooks;
        std::shared_ptr<std::uint64_t> timer;
        std::weak_ptr<ConnectionManager> manager;
        Reactor* reactor = nullptr;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->settled) {
                return;
            }
            state->settled = true;
            hooks = std::move(state->completion_hooks);
            timer = state->deadline_timer;
            manager = state->manager;
            reactor = state->reactor;
            // Nothing this stream does from here on may reach the reactor. Settlement runs
            // while the reactor that owns the connection is still alive, but a handler is not
            // obliged to return when its call ends: the operations below refuse a settled
            // stream instead of borrowing a pointer that its owner may already have dropped.
            state->reactor = nullptr;
        }
        // The wheel belongs to the reactor, and a handler that ends its own stream is
        // on a worker, so the cancellation is posted instead of called from here.
        if (timer != nullptr && reactor != nullptr) {
            reactor->post([manager, timer]() { cancel_async_timer(manager, timer); });
        }
        const Expected<Buffer> outcome =
            error == ErrorCode::OK ? Expected<Buffer>(Buffer{}) : Expected<Buffer>(error);
        run_completion_hooks(std::move(hooks), outcome);
        if (counters != nullptr) {
            note_stream_end(*counters, *state);
        }
        note_stream_audit(*state);
        forget_stream(state->connection_id, state->request_id);
        forget_handed_over(state);
    }

    // Marks a stream unusable and tells the peer why, exactly once. Both halves matter: the
    // flag wakes a handler parked in recv(), and the END is the only way the peer learns
    // that its stream is over rather than merely quiet.
    void fail_stream(const std::shared_ptr<ServerStream::State>& state, ErrorCode error) {
        codec::FrameHeader header;
        header.type = codec::MessageType::STREAM_END;
        header.status = codec::to_rpc_status(error);
        std::shared_ptr<ConnectionManager> manager;
        Reactor* reactor = nullptr;
        std::uint64_t connection_id = 0;
        std::shared_ptr<idl::MessageStream> transport;
        std::function<void(ErrorCode)> settle;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->failure != ErrorCode::OK || state->finished) {
                return;
            }
            state->failure = error;
            // This END is the stream's exit, so the handler's own end() must not add a
            // second one when it notices the failure and returns.
            state->finished = true;
            settle = state->settle;
            manager = state->manager.lock();
            reactor = state->reactor;
            connection_id = state->connection_id;
            transport = state->transport;
            header.request_id = state->request_id;
        }
        state->ready.notify_all();
        // A handler may be parked inside the transport instead of on this state's own
        // condition variable: an HTTP/2 gRPC stream waits on its own readiness, and only its
        // own fail() wakes it. Without this the worker stays inside the task and the pool
        // that owns it can never be joined, which is why a shutdown used to depend on a grace
        // timeout for a call no peer was going to end. fail() is idempotent on the transport
        // side, so the connection-closed path reaching an already ended stream is a no-op.
        if (transport != nullptr) {
            (void)transport->fail(error);
        }
        if (settle) {
            settle(error);
        }
        if (manager == nullptr || reactor == nullptr) {
            return;
        }
        reactor->post([manager = std::move(manager), connection_id, header]() {
            const Expected<void> sent = manager->send_response(connection_id, header, BufferView{},
                                                               BufferView{}, BufferView{});
            report_posted_frame(sent, connection_id, header.request_id);
        });
    }

    // Hands the stream to a worker. The task owns the handler for the length of the call
    // and ends the stream with OK when the handler returns without a verdict, which makes
    // "the handler ran out of items" and "the handler called finish()" the same thing to
    // the peer.
    void dispatch_stream(const std::shared_ptr<ServerStream::State>& state,
                         const std::shared_ptr<StreamHandler>& handler) {
        const std::uint64_t connection_id = state->connection_id;
        const std::uint64_t request_id = state->request_id;
        const std::shared_ptr<ThreadPool> pool = pool_for(state->service);
        if (pool == nullptr) {
            (void)drop_stream(connection_id, request_id, ErrorCode::OVERLOADED);
            return;
        }
        // The task ends the stream when the handler returns without a verdict, and the
        // settlement belongs to that exit rather than to the task: a stream retired by a
        // cancel, a close or a deadline is not counted a second time when the handler
        // finally notices and returns.
        const Expected<void> queued = pool->submit([handler, state]() {
            {
                ServerStream stream(state);
                except_guard(
                    [&]() {
                        (*handler)(stream);
                        (void)stream.finish();
                    },
                    [&](const char* what) {
                        TINYRPC_LOG_ERROR(
                            "stream id=%llu %.*s.%.*s threw: %s%s", state->request_id,
                            static_cast<int>(state->service.size()), state->service.data(),
                            static_cast<int>(state->method.size()), state->method.data(),
                            what != nullptr ? what : "unknown exception",
                            state->trace_fields.c_str());
                    },
                    [&]() { (void)stream.fail(ErrorCode::INTERNAL_ERROR); });
            }
        });
        if (!queued) {
            TINYRPC_LOG_WARN("worker pool rejected stream id=%llu", request_id);
            (void)drop_stream(connection_id, request_id, ErrorCode::RESOURCE_EXHAUSTED);
        }
    }

    // Requests running off the reactor, so a cancel can reach the handler that is running
    // them. Keyed by manager, connection and request id because each ConnectionManager
    // numbers its own connections and request ids are only unique on one connection.
    // Held weakly because the task owns its state: a cancel for a request that already
    // finished finds nothing, which is the right answer.
    using InflightByRequest =
        std::unordered_map<std::uint64_t, std::weak_ptr<RequestContext::State>>;
    using InflightByConnection = std::unordered_map<std::uint64_t, InflightByRequest>;

    void note_inflight(const ConnectionManager* manager_key, std::uint64_t connection_id,
                       std::uint64_t request_id,
                       const std::shared_ptr<RequestContext::State>& state) {
        std::lock_guard<std::mutex> lock(inflight_mutex_);
        inflight_[manager_key][connection_id][request_id] = state;
    }

    void drop_inflight(const ConnectionManager* manager_key, std::uint64_t connection_id,
                       std::uint64_t request_id) {
        std::lock_guard<std::mutex> lock(inflight_mutex_);
        const auto manager = inflight_.find(manager_key);
        if (manager == inflight_.end()) {
            return;
        }
        const auto connection = manager->second.find(connection_id);
        if (connection == manager->second.end()) {
            return;
        }
        connection->second.erase(request_id);
        if (connection->second.empty()) {
            manager->second.erase(connection);
        }
        if (manager->second.empty()) {
            inflight_.erase(manager);
        }
    }

    // Cancels a deadline timer only on its owning reactor: callers on another
    // thread post here first, and the timer id is cleared after cancellation so a
    // later completion cannot cancel a reused id.
    static void cancel_async_timer(const std::weak_ptr<ConnectionManager>& manager,
                                   const std::shared_ptr<std::uint64_t>& timer) {
        if (timer == nullptr || *timer == 0) {
            return;
        }
        if (const std::shared_ptr<ConnectionManager> owner = manager.lock(); owner != nullptr) {
            (void)owner->cancel_timer(*timer);
        }
        *timer = 0;
    }

    // A cancel is a silent retirement: the gate closes so a late handler reply is
    // dropped, the deadline timer is cancelled, completion hooks run once, and the
    // inflight entry and window slot are returned. The window release is posted
    // because this runs inside the decode loop and pumping here would re-enter it
    // before the current frame has been consumed.
    bool cancel_inflight(const ConnectionManager* manager_key, Connection& connection,
                         std::uint64_t request_id) {
        std::shared_ptr<RequestContext::State> state;
        bool claimed = false;
        {
            std::lock_guard<std::mutex> lock(inflight_mutex_);
            const auto manager = inflight_.find(manager_key);
            if (manager == inflight_.end()) {
                return false;
            }
            const auto connection_it = manager->second.find(connection.id());
            if (connection_it == manager->second.end()) {
                return false;
            }
            const auto request = connection_it->second.find(request_id);
            if (request == connection_it->second.end()) {
                return false;
            }
            state = request->second.lock();
            if (state == nullptr) {
                connection_it->second.erase(request);
                if (connection_it->second.empty()) {
                    manager->second.erase(connection_it);
                }
                if (manager->second.empty()) {
                    inflight_.erase(manager);
                }
                return false;
            }
            // Close the reply gate before publishing cancelled(): a handler that
            // observes cancelled() and answers immediately must lose the race.
            claimed = !state->replied.exchange(true, std::memory_order_acq_rel);
            state->cancelled.store(true, std::memory_order_release);
        }
        if (claimed && state->finish_retired) {
            state->finish_retired(ErrorCode::RPC_CANCELLED, true);
        }
        return true;
    }

    // Runs on the owning reactor (close hook, reactor-side sweep). Retirement
    // settles synchronously; the connection is already gone or not pumping here.
    void drop_connection_requests(const ConnectionManager* manager_key, std::uint64_t connection_id,
                                  ErrorCode error) {
        std::vector<std::shared_ptr<RequestContext::State>> retired;
        {
            std::lock_guard<std::mutex> lock(inflight_mutex_);
            const auto manager = inflight_.find(manager_key);
            if (manager == inflight_.end()) {
                return;
            }
            const auto connection_it = manager->second.find(connection_id);
            if (connection_it == manager->second.end()) {
                return;
            }
            for (const auto& entry : connection_it->second) {
                if (const std::shared_ptr<RequestContext::State> state = entry.second.lock();
                    state != nullptr) {
                    retired.push_back(state);
                }
            }
            manager->second.erase(connection_it);
            if (manager->second.empty()) {
                inflight_.erase(manager);
            }
        }
        for (const std::shared_ptr<RequestContext::State>& state : retired) {
            if (state->retire) {
                state->retire(error);
            }
        }
    }

    // Runs `task` on the reactor thread and waits for it to finish. A reactor
    // that is not running falls back to running it inline: there is no timer wheel
    // left to reach then, and the caller (shutdown) is the last owner of the state.
    void run_on_reactor(Reactor* reactor, std::function<void()> task) {
        if (reactor == nullptr || !reactor->running()) {
            task();
            return;
        }
        struct Signal {
            std::mutex mutex;
            std::condition_variable ready;
            bool done = false;
        };
        auto signal = std::make_shared<Signal>();
        reactor->post([task = std::move(task), signal]() mutable {
            try {
                task();
            } catch (const std::exception& error) {
                TINYRPC_LOG_ERROR("reactor retirement task failed: %s", error.what());
            } catch (...) {
                TINYRPC_LOG_ERROR("reactor retirement task failed: unknown exception");
            }
            {
                std::lock_guard<std::mutex> lock(signal->mutex);
                signal->done = true;
            }
            signal->ready.notify_all();
        });
        std::unique_lock<std::mutex> lock(signal->mutex);
        signal->ready.wait(lock, [&signal] { return signal->done; });
    }

    // Shutdown, after grace has expired: take every remaining request out of the
    // registry and retire it on the reactor that owns its timer. Batched per
    // reactor so one posted task covers all requests of an endpoint.
    void retire_all_inflight(ErrorCode error) {
        struct Batch {
            Reactor* reactor = nullptr;
            std::vector<std::shared_ptr<RequestContext::State>> states;
        };
        std::vector<Batch> batches;
        {
            std::lock_guard<std::mutex> lock(inflight_mutex_);
            for (const auto& manager : inflight_) {
                for (const auto& connection : manager.second) {
                    for (const auto& request : connection.second) {
                        const std::shared_ptr<RequestContext::State> state = request.second.lock();
                        if (state == nullptr) {
                            continue;
                        }
                        auto batch = std::find_if(batches.begin(), batches.end(),
                                                  [&](const Batch& candidate) {
                                                      return candidate.reactor == state->reactor;
                                                  });
                        if (batch == batches.end()) {
                            batches.push_back(Batch{state->reactor, {}});
                            batch = batches.end() - 1;
                        }
                        batch->states.push_back(state);
                    }
                }
            }
            inflight_.clear();
        }
        for (Batch& batch : batches) {
            Reactor* reactor = batch.reactor;
            auto retire = [states = std::move(batch.states), error]() {
                for (const std::shared_ptr<RequestContext::State>& state : states) {
                    if (state->retire) {
                        state->retire(error);
                    }
                }
            };
            run_on_reactor(reactor, std::move(retire));
        }
    }

    static bool is_compressed(const codec::FrameHeader& header) noexcept {
        return (header.flags & static_cast<std::uint8_t>(codec::FrameFlags::COMPRESSED)) != 0U;
    }

    // Compresses a reply payload when the connection agreed on it and the payload is big
    // enough for the block to pay for itself. Returns true when `scratch` holds the bytes
    // to send instead, so the caller only has to set the flag.
    bool compress_reply(const Connection& connection, BufferView payload, Buffer& scratch) const {
        if (options_.compressor == nullptr ||
            !::tinyrpc::compress::internal::worth_compressing(payload)) {
            return false;
        }
        if ((connection.peer_features() & options_.compressor->feature()) == 0U) {
            return false;
        }
        if (!options_.compressor->compress(payload, scratch)) {
            return false;
        }
        return scratch.size() < payload.size();
    }

    // What the budget a frame will be charged to can still take. A request is charged to the
    // per connection payload budget, so what is left of it is the room its payload may use; a
    // stream message is charged to its stream, and that check runs where the stream is looked
    // up, so here it only has the per frame ceiling.
    std::size_t payload_room(const Connection& connection, codec::MessageType type) const noexcept {
        if (type != codec::MessageType::UNARY_REQUEST) {
            return RPC_COMPRESSION_MAX_DECOMPRESSED_SIZE;
        }
        const std::size_t held = connection.outstanding_bytes();
        if (held >= SERVER_MAX_INFLIGHT_BYTES_PER_CONNECTION) {
            return 0U;
        }
        const std::size_t left = SERVER_MAX_INFLIGHT_BYTES_PER_CONNECTION - held;
        return left < RPC_COMPRESSION_MAX_DECOMPRESSED_SIZE ? left
                                                            : RPC_COMPRESSION_MAX_DECOMPRESSED_SIZE;
    }

    // Answers a frame the budget will not hold, before any work is spent on it. A request gets
    // the same OVERLOADED a full window sends and the connection stays up: arriving while the
    // server is busy is not the peer's fault. A stream message takes its stream down, which is
    // what the stream budget does to one that goes over after the fact.
    bool refuse_over_budget(Connection& connection, Endpoint& endpoint, const codec::Frame& encoded,
                            std::size_t room) {
        TINYRPC_LOG_DEBUG("connection id=%llu sent more than the %zu bytes left of its budget%s",
                          connection.id(), room, codec::trace_log_fields(encoded.metadata).c_str());
        if (encoded.header.type == codec::MessageType::STREAM_MESSAGE) {
            if (stream_budget_log_.admit()) {
                TINYRPC_LOG_WARN("stream id=%llu sent an oversized compressed message",
                                 encoded.header.request_id);
            }
            (void)drop_stream(connection.id(), encoded.header.request_id,
                              ErrorCode::RESOURCE_EXHAUSTED);
            return true;
        }
        note_failure(*endpoint.counters);
        const trace::Span span = begin_span(encoded.metadata);
        export_span(span, encoded.service_name.as_string_view(),
                    encoded.method_name.as_string_view(), codec::RpcStatus::RESOURCE_EXHAUSTED);
        return send_reply(connection, endpoint, encoded, codec::RpcStatus::RESOURCE_EXHAUSTED,
                          BufferView{}, false, 0.0, span);
    }

    bool handle_frame(Connection& connection, const codec::Frame& encoded, Endpoint& endpoint) {
        // A compressed payload is expanded here, once, before anything reads it: routing,
        // the chain and the handler then see the bytes the caller wrote and none of them
        // needs to know compression exists. The frame is copied rather than edited because
        // its views point into the decoder's read buffer. A frame the budget cannot hold is
        // refused on the size its block declares, before this expansion runs.
        Buffer expanded;
        codec::Frame plain;
        const codec::Frame* source = &encoded;
        // Where the bytes a handler will read live: the expansion for a compressed
        // request, the connection's read buffer otherwise. The unary worker path pins
        // that storage instead of copying the payload out of it.
        bool expanded_payload = false;
        if (is_compressed(encoded.header)) {
            if (encoded.header.type != codec::MessageType::UNARY_REQUEST &&
                encoded.header.type != codec::MessageType::STREAM_MESSAGE) {
                // A payload may travel compressed on the two frames that carry application
                // bytes: a request and a stream message. A control frame that claims to
                // would be answered from bytes nobody compressed, so it is refused instead
                // of guessed at.
                TINYRPC_LOG_WARN("connection id=%llu sent a compressed control frame type=%u",
                                 connection.id(), static_cast<unsigned>(encoded.header.type));
                note_failure(*endpoint.counters);
                return false;
            }
            if (options_.compressor == nullptr) {
                // The peer compressed without this server ever advertising the feature.
                TINYRPC_LOG_WARN(
                    "connection id=%llu compressed a payload that was never "
                    "negotiated",
                    connection.id());
                note_failure(*endpoint.counters);
                return false;
            }
            // What the budget this frame will be charged to can still take. A request is
            // charged to the per connection payload budget by `note_request_started` below,
            // with the expanded size, so the room left there is what the block may claim.
            const std::size_t room = payload_room(connection, encoded.header.type);
            const std::optional<std::size_t> declared =
                options_.compressor->declared_size(encoded.payload);
            if (declared.has_value() && declared.value() > room) {
                return refuse_over_budget(connection, endpoint, encoded, room);
            }
            // A block that declares its size is inflated inside that claim, one that does not is
            // inflated inside the room that is left: either way the allocation cannot outgrow
            // the budget the frame is charged to.
            const std::size_t bound = declared.value_or(room);
            const Expected<void> unpacked =
                options_.compressor->decompress(encoded.payload, bound, expanded);
            if (!unpacked) {
                if (unpacked.error() == ErrorCode::LIMIT_EXCEEDED) {
                    // An undeclared block that grew past the room, or a claim the decoder could
                    // not honour: the budget refused it, and the peer's framing is not at fault.
                    return refuse_over_budget(connection, endpoint, encoded, room);
                }
                TINYRPC_LOG_WARN("connection id=%llu sent an unreadable compressed payload: %s",
                                 connection.id(),
                                 std::string(tinyrpc::to_string(unpacked.error())).c_str());
                note_failure(*endpoint.counters);
                return false;
            }
            plain = encoded;
            plain.payload = expanded.view();
            plain.header.flags = static_cast<std::uint8_t>(
                plain.header.flags & ~static_cast<std::uint8_t>(codec::FrameFlags::COMPRESSED));
            source = &plain;
            expanded_payload = true;
        }
        const codec::Frame& frame = *source;
        const Buffer& payload_source = expanded_payload ? expanded : connection.read_buffer();
        EndpointCounters& counters = *endpoint.counters;
        // The same rule for a payload that arrived plain. A compressed frame was checked above
        // against the size its block declares; this is the frame that carried its bytes on the
        // wire, so the bytes it holds are the request's own answer to "does it fit". Charging
        // it here is what turns the budget below from an approximation that overshoots by one
        // frame into a ceiling.
        if (!expanded_payload && frame.header.type == codec::MessageType::UNARY_REQUEST) {
            const std::size_t room = payload_room(connection, frame.header.type);
            if (frame.payload.size() > room) {
                return refuse_over_budget(connection, endpoint, frame, room);
            }
        }
        if (frame.header.type == codec::MessageType::PING) {
            return handle_ping(connection, frame);
        }
        if (frame.header.type == codec::MessageType::STREAM_CANCEL) {
            return handle_cancel(connection, frame, endpoint);
        }
        if (frame.header.type == codec::MessageType::STREAM_START) {
            return handle_stream_start(connection, endpoint, frame);
        }
        if (frame.header.type == codec::MessageType::STREAM_MESSAGE) {
            return handle_stream_message(connection, frame);
        }
        if (frame.header.type == codec::MessageType::STREAM_WINDOW_UPDATE) {
            return handle_stream_window_update(connection, frame);
        }
        if (frame.header.type == codec::MessageType::STREAM_END) {
            return handle_stream_end(connection, frame);
        }
        if (frame.header.type != codec::MessageType::UNARY_REQUEST) {
            TINYRPC_LOG_WARN("connection id=%llu sent a non unary request frame", connection.id());
            note_failure(counters);
            return false;
        }

        // The span of this request, inactive when no exporter is attached. Started
        // before routing so a request that is refused still produces one: a span
        // that says SERVICE_NOT_FOUND or DEADLINE_EXCEEDED is half the reason to
        // collect them.
        const trace::Span span = begin_span(frame.metadata);

        // The peer's metadata plus the ids this request runs under, so every log line
        // of the request names the same trace as the exported span. Without an
        // exporter the span is inactive and the frame's metadata stands as it
        // arrived, which is the untraced behavior of every earlier version.
        codec::FrameMetadata metadata = frame.metadata;
        if (span.active()) {
            metadata.trace_id = span.trace_id();
            metadata.span_id = span.span_id();
        }

        // The peer's share, asked before this request takes a slot: a connection that is asking
        // faster than its share is answered rather than closed. Arriving while its own earlier
        // requests are still running is not a fault in the framing, and dropping the socket would
        // take the pipelined work on it down with the one request that was over the line.
        //
        // The status names the budget, not the process: RESOURCE_EXHAUSTED is what every refusal
        // by a count answers, so a caller can tell "my share is spent" from "this peer is busy or
        // going away" -- the second is what the draining check below still says with OVERLOADED.
        if (const std::shared_ptr<net::AdmissionAccounting>& admission = connection.admission();
            admission != nullptr && !admission->admit_request()) {
            note_failure(counters);
            if (edge_quota_log_.admit()) {
                TINYRPC_LOG_WARN("connection id=%llu refused: edge policy request quota",
                                 static_cast<unsigned long long>(connection.id()));
            }
            export_span(span, frame.service_name.as_string_view(),
                        frame.method_name.as_string_view(), codec::RpcStatus::RESOURCE_EXHAUSTED);
            return send_reply(connection, endpoint, frame, codec::RpcStatus::RESOURCE_EXHAUSTED,
                              BufferView{}, false, 0.0, span);
        }

        if (draining_.load(std::memory_order_acquire)) {
            codec::FrameHeader overloaded;
            overloaded.type = codec::MessageType::UNARY_RESPONSE;
            overloaded.status = codec::RpcStatus::OVERLOADED;
            overloaded.request_id = frame.header.request_id;
            const Buffer empty;
            (void)connection.send_frame(overloaded, frame.service_name, frame.method_name,
                                        empty.view());
            note_failure(counters);
            export_span(span, frame.service_name.as_string_view(),
                        frame.method_name.as_string_view(), codec::RpcStatus::OVERLOADED);
            return true;
        }

        // An atomic read-modify-write, not a store of a load. The reactor that receives the
        // request and every completion it posts write this counter, and total_inflight()
        // polls it as the drain predicate; relaxed ordering is enough for a count nothing
        // orders against, but load-then-store loses updates the moment the writers are not
        // the same thread, which today only holds by accident.
        counters.inflight.fetch_add(1, std::memory_order_relaxed);
        note_request(counters);

        // A request whose deadline has already passed is answered instead of
        // dispatched: the caller stopped waiting before the frame arrived, so
        // running the handler would only take a slot from a live call. Deadlines
        // that expire while a request is already running need a timer and are a
        // later change.
        const codec::RpcStatus deadline_verdict = expired_deadline(metadata);
        if (deadline_verdict != codec::RpcStatus::OK) {
            note_failure(counters);
            TINYRPC_LOG_DEBUG("request id=%llu arrived after its deadline (status=%u)%s",
                              frame.header.request_id, static_cast<unsigned>(deadline_verdict),
                              codec::trace_log_fields(metadata).c_str());
            return send_reply(connection, endpoint, frame, deadline_verdict, BufferView{}, false,
                              0.0, span);
        }

        const std::string_view service_name = frame.service_name.as_string_view();
        const std::string_view method_name = frame.method_name.as_string_view();
        const ServiceEntry* entry = find_entry(service_name);
        if (entry == nullptr) {
            TINYRPC_LOG_WARN("request id=%llu references unknown service %.*s%s",
                             frame.header.request_id, static_cast<int>(service_name.size()),
                             service_name.data(), codec::trace_log_fields(metadata).c_str());
            note_failure(counters);
            return send_reply(connection, endpoint, frame, codec::RpcStatus::SERVICE_NOT_FOUND,
                              BufferView{}, false, 0.0, span);
        }

        // The chain works on a copy of the metadata, so a link may resolve an identity
        // or attach something of its own without deciding what the handler sees: the
        // credential that proved the caller never reaches a service that could log it.
        codec::FrameMetadata chain_metadata = metadata;
        CallContext call(service_name, method_name, chain_metadata, frame.payload);
        call.connection_id = connection.id();
        call.request_id = frame.header.request_id;
        // The address the accept path recorded, not one asked for here: getpeername()
        // per call is a syscall on the hot path, and a link that limits by peer only
        // needs the text.
        call.peer = connection.peer_address();

        if (entry->async_handler != nullptr) {
            // The links run here, on the reactor, and only decide admission. The handler is
            // enqueued after the chain has unwound, so an outer link that refuses or throws
            // after next() cannot race a handler that is already running. The answer leaves
            // from the worker through reply(), where the completion hooks run.
            const Expected<Buffer> admitted = except_guard(
                [&]() {
                    return interceptors_.invoke_deferred(
                        call, [&]() -> Expected<Buffer> { return Buffer{}; });
                },
                [&](const char* what) {
                    TINYRPC_LOG_ERROR("request id=%llu %.*s.%.*s threw: %s%s",
                                      frame.header.request_id,
                                      static_cast<int>(service_name.size()), service_name.data(),
                                      static_cast<int>(method_name.size()), method_name.data(),
                                      what != nullptr ? what : "unknown exception",
                                      codec::trace_log_fields(metadata).c_str());
                });
            if (!admitted) {
                run_completion_hooks(call.take_completion_hooks(), admitted);
                note_failure(counters);
                return send_reply(connection, endpoint, frame,
                                  codec::to_rpc_status(admitted.error()), BufferView{}, false, 0.0,
                                  span, call.retry_hint_ms);
            }
            if (!dispatch_async(endpoint, entry->async_handler, connection.id(), frame, metadata,
                                connection.peer_features(), span, payload_source,
                                call.take_completion_hooks())) {
                // The queue is full. The request never reached a handler, so the
                // caller is told so right away instead of waiting for the pool. A spent
                // worker queue is a spent budget like any other, so it is answered with
                // RESOURCE_EXHAUSTED rather than OVERLOADED: nothing is wrong with this peer
                // beyond having asked at the wrong moment.
                note_failure(counters);
                return send_reply(connection, endpoint, frame, codec::RpcStatus::RESOURCE_EXHAUSTED,
                                  BufferView{}, false, 0.0, span);
            }
            // Fills one slot of the per connection window. The decode loop stops
            // reading once it is full; the answering completion reopens it.
            connection.note_request_started(frame.header.request_id, frame.payload.size());
            return true;
        }

        // Only the chain and the handler are timed. Framing, socket work and queueing
        // are deliberately outside the histogram, because operator capacity and
        // timeout decisions are about service time, not about transport cost.
        const bool timed = metrics_.load(std::memory_order_acquire) != nullptr;
        const auto started = Clock::now();

        // A chain of admission links cannot rewrite the payload, so an in-place handler still
        // encodes into the connection's scratch and the capacity survives to the next request.
        // The links run first, which is what keeps the server's own shed in force on this path
        // too: the tail writes into the scratch and answers with an empty buffer, because here
        // the reply is the scratch, not the value the chain returns.
        if (entry->in_place_handler != nullptr && entry->handler == nullptr &&
            !interceptors_.rewrites_payload()) {
            Buffer& out = connection.reply_scratch();
            out.clear();
            const Expected<Buffer> served = except_guard(
                [&]() -> Expected<Buffer> {
                    return interceptors_.invoke(call, [&]() -> Expected<Buffer> {
                        const Expected<void> encoded =
                            (*entry->in_place_handler)(method_name, frame.payload, out);
                        if (!encoded) {
                            return encoded.error();
                        }
                        return Buffer{};
                    });
                },
                [&](const char* what) {
                    TINYRPC_LOG_ERROR("request id=%llu %.*s.%.*s threw: %s%s",
                                      frame.header.request_id,
                                      static_cast<int>(service_name.size()), service_name.data(),
                                      static_cast<int>(method_name.size()), method_name.data(),
                                      what != nullptr ? what : "unknown exception",
                                      codec::trace_log_fields(metadata).c_str());
                });
            const double handler_seconds =
                timed ? std::chrono::duration<double>(Clock::now() - started).count() : 0.0;
            if (!served) {
                note_failure(counters);
                TINYRPC_LOG_WARN("request id=%llu %.*s.%.*s failed: %s%s", frame.header.request_id,
                                 static_cast<int>(service_name.size()), service_name.data(),
                                 static_cast<int>(method_name.size()), method_name.data(),
                                 std::string(tinyrpc::to_string(served.error())).c_str(),
                                 codec::trace_log_fields(metadata).c_str());
                // A handler that threw may have written part of a reply before it did, and the
                // caller never sees that: the scratch must not carry it into the next request.
                out.clear();
                return send_reply(connection, endpoint, frame, codec::to_rpc_status(served.error()),
                                  BufferView{}, true, handler_seconds, span, call.retry_hint_ms);
            }
            TINYRPC_LOG_DEBUG("request id=%llu %.*s.%.*s served in place (%zu bytes)%s",
                              frame.header.request_id, static_cast<int>(service_name.size()),
                              service_name.data(), static_cast<int>(method_name.size()),
                              method_name.data(), out.size(),
                              codec::trace_log_fields(metadata).c_str());
            return send_reply(connection, endpoint, frame, codec::RpcStatus::OK, out.view(), true,
                              handler_seconds, span);
        }

        // An in-place handler behind a chain still gets a buffer, but one the chain owns:
        // it is handed over with the payload, so a link that keeps or replaces it is safe.
        Buffer chained_out;
        Expected<Buffer> handled = except_guard(
            [&]() {
                return interceptors_.invoke(call, [&]() -> Expected<Buffer> {
                    if (entry->in_place_handler != nullptr && entry->handler == nullptr) {
                        chained_out.clear();
                        const Expected<void> encoded =
                            (*entry->in_place_handler)(method_name, frame.payload, chained_out);
                        if (!encoded) {
                            return encoded.error();
                        }
                        return std::move(chained_out);
                    }
                    return (*entry->handler)(method_name, frame.payload);
                });
            },
            [&](const char* what) {
                TINYRPC_LOG_ERROR("request id=%llu %.*s.%.*s threw: %s%s", frame.header.request_id,
                                  static_cast<int>(service_name.size()), service_name.data(),
                                  static_cast<int>(method_name.size()), method_name.data(),
                                  what != nullptr ? what : "unknown exception",
                                  codec::trace_log_fields(metadata).c_str());
            });
        const double handler_seconds =
            timed ? std::chrono::duration<double>(Clock::now() - started).count() : 0.0;

        codec::RpcStatus status = codec::RpcStatus::OK;
        Buffer response;
        if (!handled) {
            const ErrorCode error = handled.error();
            status = codec::to_rpc_status(error);
            note_failure(counters);
            // A capacity refusal is the deployment doing what it was told, and it repeats as
            // fast as the peer sends: the millionth line says nothing the first did not, so the
            // gate keeps the first of each window and rolls the rest into a count. Every other
            // failure is a defect the deployment has to see one call at a time.
            if (!is_capacity_refusal(error) || refused_request_log_.admit()) {
                TINYRPC_LOG_WARN("request id=%llu %.*s.%.*s failed: %s%s", frame.header.request_id,
                                 static_cast<int>(service_name.size()), service_name.data(),
                                 static_cast<int>(method_name.size()), method_name.data(),
                                 std::string(tinyrpc::to_string(handled.error())).c_str(),
                                 codec::trace_log_fields(metadata).c_str());
            }
        } else {
            response = std::move(handled.value());
            TINYRPC_LOG_DEBUG("request id=%llu %.*s.%.*s served (%zu bytes)%s",
                              frame.header.request_id, static_cast<int>(service_name.size()),
                              service_name.data(), static_cast<int>(method_name.size()),
                              method_name.data(), response.size(),
                              codec::trace_log_fields(metadata).c_str());
        }

        return send_reply(connection, endpoint, frame, status, response.view(), true,
                          handler_seconds, span, call.retry_hint_ms);
    }

    // Hands one frame to the worker pool and returns whether it was accepted.
    // The frame's views point into the connection's read buffer, which is reused as
    // soon as this callback returns, so the payload is pinned out of `payload_source`
    // rather than copied: the share keeps the read storage alive until the handler
    // drops the request, and the connection copies its live region into fresh
    // storage instead of moving bytes a share can see. `payload_source` is the read
    // buffer for a plain request and the expansion for a compressed one.
    bool dispatch_async(Endpoint& endpoint, const std::shared_ptr<AsyncHandler>& handler,
                        std::uint64_t connection_id, const codec::Frame& frame,
                        const codec::FrameMetadata& metadata, std::uint32_t peer_features,
                        const trace::Span& span, const Buffer& payload_source,
                        std::vector<CompletionHook> completion_hooks) {
        auto state = std::make_shared<RequestContext::State>();
        state->service = std::string(frame.service_name.as_string_view());
        state->method = std::string(frame.method_name.as_string_view());
        state->request_id = frame.header.request_id;
        // Copied, not referenced: the frame's views point into the connection's
        // read buffer, and so does the metadata block it was parsed from. The ids in
        // it are the ones the span was started with, minted ones included, so a
        // handler that forwards this context continues the same trace.
        state->metadata = metadata;
        state->completion_hooks = std::move(completion_hooks);

        const ConnectionManager* manager_key = endpoint.manager.get();
        const bool timed = metrics_.load(std::memory_order_acquire) != nullptr;
        const auto dispatched = Clock::now();
        // Built once here, because the completion runs on a thread that no longer
        // has the frame: the trace ids travel with the request, so the log line
        // written after the handler returns can still name the trace.
        std::string trace_fields = codec::trace_log_fields(frame.metadata);
        // Written by the worker when it picks the task up and read by the
        // completion: an atomic, because a handler is free to answer from yet
        // another thread. Shared rather than stored in the state, so the
        // completion never has to hold the state it belongs to.
        auto queue_micros = std::make_shared<std::atomic<std::uint64_t>>(0);
        // Id of the deadline timer guarding this request, 0 when there is none.
        // Shared with the state so retirement can cancel it from whichever
        // reactor-side path runs last.
        auto deadline_timer = std::make_shared<std::uint64_t>(0);
        state->deadline_timer = deadline_timer;
        state->manager = endpoint.manager;
        state->reactor = endpoint.reactor;
        state->connection_id = connection_id;

        // The completion runs on a worker thread, so it hops back to the reactor
        // that owns the connection before touching the connection, its counters
        // or the metrics registry. Captures are per-POD plus a weak reference to
        // the manager, which keeps a completion that arrives after stop() from
        // reaching a destroyed manager.
        state->complete = [weak_core = weak_from_this(), counters = endpoint.counters.get(),
                           manager = std::weak_ptr<ConnectionManager>(endpoint.manager),
                           manager_key, reactor = endpoint.reactor, connection_id,
                           request_id = state->request_id, service = state->service,
                           method = state->method, dispatched, timed, queue_micros, deadline_timer,
                           trace_fields, span, peer_features](Expected<Buffer>&& result) {
            // A handler can return after stop() gave up on its pool. The core is reached
            // weakly, so a completion that arrives then drops its result instead of writing
            // through a server that no longer exists.
            const std::shared_ptr<RpcServerCore> core = weak_core.lock();
            if (core == nullptr) {
                return;
            }
            reactor->post([core, counters, manager, manager_key, connection_id, request_id, service,
                           method, dispatched, timed, queue_micros, deadline_timer, trace_fields,
                           span, peer_features, result = std::move(result)]() mutable {
                // The request is answering, so its deadline no longer applies.
                core->cancel_async_timer(manager, deadline_timer);
                core->complete_async(counters, manager, manager_key, connection_id, request_id,
                                     service, method, std::move(result), dispatched, timed,
                                     queue_micros->load(std::memory_order_relaxed), trace_fields,
                                     span, peer_features, true, false);
            });
        };

        // Settlement for a call retired by cancel, connection close or shutdown:
        // cancel the timer, run hooks once, and account silently without a frame.
        auto finish_retired =
            [weak_core = weak_from_this(), weak_state = std::weak_ptr<RequestContext::State>(state),
             counters = endpoint.counters.get(),
             manager = std::weak_ptr<ConnectionManager>(endpoint.manager), manager_key,
             reactor = endpoint.reactor, connection_id, request_id = state->request_id,
             service = state->service, method = state->method, dispatched, timed, queue_micros,
             deadline_timer, trace_fields, span,
             peer_features](ErrorCode error, bool defer_window_release) {
                const std::shared_ptr<RpcServerCore> core = weak_core.lock();
                const std::shared_ptr<RequestContext::State> active = weak_state.lock();
                if (core == nullptr || active == nullptr) {
                    return;
                }
                core->cancel_async_timer(manager, deadline_timer);
                Expected<Buffer> outcome(error);
                run_completion_hooks(std::move(active->completion_hooks), outcome);
                core->complete_async(counters, manager, manager_key, connection_id, request_id,
                                     service, method, std::move(outcome), dispatched, timed,
                                     queue_micros->load(std::memory_order_relaxed), trace_fields,
                                     span, peer_features, false, defer_window_release);
                if (defer_window_release && reactor != nullptr) {
                    // Safe to pump now: the posted task runs after the decode loop
                    // finishes consuming the frame that triggered the retirement.
                    reactor->post([manager, connection_id, request_id]() {
                        if (const std::shared_ptr<ConnectionManager> owner = manager.lock();
                            owner != nullptr) {
                            owner->finish_request(connection_id, request_id);
                        }
                    });
                }
            };
        state->finish_retired = finish_retired;
        state->retire = [weak_state = std::weak_ptr<RequestContext::State>(state),
                         finish_retired](ErrorCode error) {
            const std::shared_ptr<RequestContext::State> active = weak_state.lock();
            if (active == nullptr) {
                return;
            }
            if (active->replied.exchange(true, std::memory_order_acq_rel)) {
                return;
            }
            finish_retired(error, false);
        };

        // Expiry while the handler runs. The timer answers through the same
        // reply-once gate as the handler, so whichever is first wins and the other
        // becomes a no-op: a handler that is simply slow is cut off with
        // DEADLINE_EXCEEDED and its slot returns to the window, while a handler
        // that answers in time cancels the timer above.
        //
        // Armed before the task reaches the pool, so the handler cannot answer
        // before the id is stored.
        if (frame.metadata.deadline_unix_ms.has_value()) {
            // Captures the state, not a RequestContext: the context is move only,
            // and the timer holds its own reference anyway.
            *deadline_timer = endpoint.manager->schedule_timer(
                deadline_delay_ms(*frame.metadata.deadline_unix_ms), [state, deadline_timer]() {
                    // The wheel has already consumed this handle; clear it so the
                    // completion that follows does not cancel a fired id.
                    *deadline_timer = 0;
                    RequestContext deadline_reply(state);
                    deadline_reply.reply(ErrorCode::DEADLINE_EXCEEDED);
                });
        }

        // Registered before the task reaches the pool, so a cancel cannot arrive for a
        // request that is running but not yet findable.
        note_inflight(manager_key, connection_id, state->request_id, state);

        // A task that never enters the pool is refused here: the gate closes, the armed
        // timer is cancelled, hooks observe the same error the frame will carry, and the
        // inflight entry disappears. The caller still sends the single frame for it.
        auto refuse_dispatch = [&](ErrorCode error) {
            const bool claimed = !state->replied.exchange(true, std::memory_order_acq_rel);
            cancel_async_timer(state->manager, deadline_timer);
            drop_inflight(manager_key, connection_id, state->request_id);
            if (claimed) {
                const Expected<Buffer> refused(error);
                run_completion_hooks(std::move(state->completion_hooks), refused);
            }
        };

        const std::shared_ptr<ThreadPool> pool = pool_for(state->service);
        if (pool == nullptr) {
            refuse_dispatch(ErrorCode::OVERLOADED);
            return false;
        }
        const Expected<void> queued =
            pool->submit([handler, state, queue_micros, dispatched, trace_fields,
                          request = payload_source.pin(frame.payload)]() mutable {
                const auto picked = Clock::now();
                queue_micros->store(
                    static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::microseconds>(picked - dispatched)
                            .count()),
                    std::memory_order_relaxed);
                except_guard([&]() { (*handler)(RequestContext(state), std::move(request)); },
                             [&](const char* what) {
                                 TINYRPC_LOG_ERROR(
                                     "request id=%llu %.*s.%.*s threw: %s%s", state->request_id,
                                     static_cast<int>(state->service.size()), state->service.data(),
                                     static_cast<int>(state->method.size()), state->method.data(),
                                     what != nullptr ? what : "unknown exception",
                                     trace_fields.c_str());
                             },
                             [&]() { RequestContext(state).reply(ErrorCode::INTERNAL_ERROR); });
            });
        if (!queued) {
            refuse_dispatch(ErrorCode::RESOURCE_EXHAUSTED);
            TINYRPC_LOG_WARN("worker pool rejected request id=%llu: %s%s", frame.header.request_id,
                             std::string(tinyrpc::to_string(queued.error())).c_str(),
                             trace_fields.c_str());
            return false;
        }
        return true;
    }

    // Reactor thread: writes the answer of an async request and closes its
    // inflight window. `dispatched` is when the frame was queued and
    // `queue_micros` when a worker picked it up, so the two histograms split the
    // wait for a worker from the time the handler itself took. `trace_fields` is
    // the request's trace context, formatted at dispatch.
    void complete_async(EndpointCounters* counters, const std::weak_ptr<ConnectionManager>& manager,
                        const ConnectionManager* manager_key, std::uint64_t connection_id,
                        std::uint64_t request_id, const std::string& service,
                        const std::string& method, Expected<Buffer> result,
                        Clock::time_point dispatched, bool timed, std::uint64_t queue_micros,
                        const std::string& trace_fields, const trace::Span& span,
                        std::uint32_t peer_features, bool send_frame, bool defer_window_release) {
        // The request is leaving whether it was answered, cancelled, closed or
        // timed out, so it stops being a cancel target here and not at any exit.
        drop_inflight(manager_key, connection_id, request_id);
        codec::RpcStatus status = codec::RpcStatus::OK;
        Buffer response;
        if (!result) {
            status = codec::to_rpc_status(result.error());
            note_failure(*counters);
            TINYRPC_LOG_WARN(
                "request id=%llu %s.%s failed: %s%s", request_id, service.c_str(), method.c_str(),
                std::string(tinyrpc::to_string(result.error())).c_str(), trace_fields.c_str());
        } else {
            response = std::move(result.value());
        }
        const double elapsed =
            timed ? std::chrono::duration<double>(Clock::now() - dispatched).count() : 0.0;
        const double queued = static_cast<double>(queue_micros) / 1'000'000.0;
        // Service time for this path starts when a worker picked the task up, so
        // a saturated pool shows up as queueing instead of as slow handlers.
        const double served = elapsed > queued ? elapsed - queued : 0.0;

        if (send_frame) {
            codec::FrameHeader header;
            header.type = codec::MessageType::UNARY_RESPONSE;
            header.status = status;
            header.request_id = request_id;
            // The connection is not reachable from here (this runs on the reactor, but the
            // peer's features were read when the request was dispatched), so the bits travel
            // with the completion.
            Buffer squeezed;
            BufferView payload = response.view();
            if (options_.compressor != nullptr &&
                ::tinyrpc::compress::internal::worth_compressing(response.view()) &&
                (peer_features & options_.compressor->feature()) != 0U &&
                options_.compressor->compress(response.view(), squeezed) &&
                squeezed.size() < response.size()) {
                header.flags |= static_cast<std::uint8_t>(codec::FrameFlags::COMPRESSED);
                payload = squeezed.view();
            }
            const std::shared_ptr<ConnectionManager> owner = manager.lock();
            if (owner == nullptr) {
                TINYRPC_LOG_WARN("dropping the reply to request id=%llu: the server is gone",
                                 request_id);
            } else {
                const Expected<void> sent = owner->send_response(
                    connection_id, header, BufferView(service.data(), service.size()),
                    BufferView(method.data(), method.size()), payload);
                if (!sent && sent.error() != ErrorCode::NOT_FOUND) {
                    TINYRPC_LOG_WARN("reply to request id=%llu failed: %s%s", request_id,
                                     std::string(tinyrpc::to_string(sent.error())).c_str(),
                                     trace_fields.c_str());
                }
            }
        }
        // Method level metrics stay on for async services as well, so traffic per
        // service and method does not silently depend on where the handler runs.
        note_rpc(*counters, service, method, true, status, served, span);
        if (timed) {
            note_queue(*counters, queued, span);
        }
        // Closed after the outcome is recorded, so a caller that sees inflight at
        // zero also sees this request in the metrics.
        counters->inflight.fetch_sub(1, std::memory_order_relaxed);
        // Exported once, because this completion runs once: the reply-once gate
        // means the deadline timer and the handler cannot both land here, so a
        // request that was cut off produces one DEADLINE_EXCEEDED span rather than
        // one per participant.
        export_span(span, service, method, status);
        if (!send_frame && !defer_window_release) {
            // Silent retirement returns the connection's request-window slot here:
            // there is no response frame whose send path would do it.
            if (const std::shared_ptr<ConnectionManager> owner = manager.lock(); owner != nullptr) {
                owner->finish_request(connection_id, request_id);
            }
        }
    }

    // Tail shared by every reply path that already incremented inflight.
    // The counter is decremented after the frame is handed to the socket, so a
    // graceful shutdown that observes inflight == 0 can assume the answer left.
    // Milliseconds since the unix epoch. The deadline on the wire is absolute wall
    // clock, so this is the only clock the deadline checks read; the reactor's
    // steady clock stays for durations.
    static std::uint64_t wall_now_ms() noexcept {
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
    }

    // How long from now the wheel should wait, clamped to the wheel's useful
    // horizon. A deadline that has already passed gets 0, which fires on the next
    // tick rather than now: the frame was still dispatching, so the request may
    // have a little time left by the time the timer runs.
    static std::uint32_t deadline_delay_ms(std::uint64_t deadline_unix_ms) noexcept {
        const std::uint64_t now_ms = wall_now_ms();
        if (deadline_unix_ms <= now_ms) {
            return 0;
        }
        const std::uint64_t remaining = deadline_unix_ms - now_ms;
        return remaining > RPC_MAX_DEADLINE_TIMER_MS
                   ? static_cast<std::uint32_t>(RPC_MAX_DEADLINE_TIMER_MS)
                   : static_cast<std::uint32_t>(remaining);
    }

    // OK when the frame carries no deadline, or when that deadline is still in
    // the future. The comparison is against the wall clock because the deadline
    // is an absolute unix epoch value: a peer whose clock runs ahead gets its
    // requests answered with DEADLINE_EXCEEDED, which is the honest reading of a
    // deadline it already considers over.
    static codec::RpcStatus expired_deadline(const codec::FrameMetadata& metadata) noexcept {
        if (!metadata.deadline_unix_ms.has_value()) {
            return codec::RpcStatus::OK;
        }
        return wall_now_ms() >= *metadata.deadline_unix_ms ? codec::RpcStatus::DEADLINE_EXCEEDED
                                                           : codec::RpcStatus::OK;
    }

    // The payload arrives as a view, not as a buffer: an in-place handler encoded it into
    // the connection's scratch, and moving that scratch into this function would hand its
    // capacity away exactly when the next request could have reused it. The bytes are copied
    // into the connection's write buffer before this returns either way, so a view is
    // sufficient and the caller keeps its storage.
    bool send_reply(Connection& connection, Endpoint& endpoint, const codec::Frame& frame,
                    codec::RpcStatus status, BufferView response, bool routed,
                    double handler_seconds, const trace::Span& span,
                    std::uint32_t retry_after_ms = 0) {
        codec::FrameHeader header;
        header.type = codec::MessageType::UNARY_RESPONSE;
        header.status = status;
        header.request_id = frame.header.request_id;
        // The one thing a refusal knows that the caller cannot: when the capacity comes back.
        // Only a link that sheds on capacity has an opinion, so an answer to a call that ran --
        // or to one refused for any other reason -- keeps the metadata-free shape.
        codec::FrameMetadata reply_metadata;
        if (retry_after_ms != 0) {
            reply_metadata.retry_hint_ms = retry_after_ms;
        }
        Buffer squeezed;
        BufferView payload = response;
        if (compress_reply(connection, response, squeezed)) {
            header.flags |= static_cast<std::uint8_t>(codec::FrameFlags::COMPRESSED);
            payload = squeezed.view();
        }
        // The body already lives in a buffer this call holds — the connection's reply
        // scratch, or the buffer the handler returned — so it goes out next to the prefix
        // instead of being copied into the backlog first.
        const Expected<void> sent = connection.send_frame_scattered(
            header, frame.service_name, frame.method_name, payload, reply_metadata);
        EndpointCounters& counters = *endpoint.counters;
        counters.inflight.fetch_sub(1, std::memory_order_relaxed);
        note_rpc(counters, frame.service_name.as_string_view(), frame.method_name.as_string_view(),
                 routed, status, handler_seconds, span);
        // After the accounting, so a test that waits for the request to leave also
        // finds the span. A refused request exports one too: the status is the
        // interesting part.
        export_span(span, frame.service_name.as_string_view(), frame.method_name.as_string_view(),
                    status);
        if (!sent) {
            TINYRPC_LOG_WARN("connection id=%llu response send failed: %s", connection.id(),
                             std::string(tinyrpc::to_string(sent.error())).c_str());
            return false;
        }
        return true;
    }

    // Starts the span of one request: the trace the peer named or a fresh one, a span id of
    // this hop's own, the peer's span id as its parent, and then the sampler's verdict.
    // Inactive when no exporter is attached, which is the whole of the switch: an inactive
    // span costs one branch and no clock read.
    trace::Span begin_span(const codec::FrameMetadata& metadata) {
        if (options_.exporter == nullptr) {
            return trace::Span{};
        }
        const codec::TraceId trace_id =
            metadata.trace_id.has_value() ? *metadata.trace_id : trace::new_trace_id();
        // The peer's span id is the parent of this one rather than this one: one hop is two
        // spans joined by a parent link, which is what a collector draws and what OTLP
        // exports. A peer that sent no span id leaves the parent at zero, which is a root.
        const std::uint64_t parent_span_id = metadata.span_id.value_or(0);
        const std::uint64_t span_id = trace::new_span_id();
        const bool sampled =
            options_.sampler == nullptr ? true : options_.sampler->should_sample(trace_id);
        return trace::Span(trace_id, span_id, parent_span_id, sampled);
    }

    // Hands one finished span to the exporter, if the sampler kept it. Called on the
    // reactor thread and never blocks beyond whatever the exporter does with the
    // record, which is why an exporter is documented as non blocking.
    void export_span(const trace::Span& span, std::string_view service, std::string_view method,
                     codec::RpcStatus status) {
        if (!span.sampled() || options_.exporter == nullptr) {
            return;
        }
        options_.exporter->export_span(
            span.record(service, method, status, trace::SpanKind::SERVER));
    }

    // Keeps the pre-Options constructors source compatible: they carry
    // connection settings only, and a server built that way has no workers.
    static Options only_connections(ConnectionManager::Options connections) {
        Options options;
        options.connections = std::move(connections);
        return options;
    }

    Options options_;

    // The record layer handed over directly (the seam that predates the assembly), captured so
    // that one entry point can decide between it and `options_.tls`.
    tls::Custom custom_layer_;
    bool owns_reactors_ = false;
    bool failed_ = false;
    // Why the chain could not be wired, kept so start() can report the configuration mistake
    // itself instead of a socket error. OK means the chain is exactly what Options asked for.
    ErrorCode wire_error_ = ErrorCode::OK;
    std::uint16_t port_ = 0;
    // Shared listener of the reactor pool, registered on the first reactor.
    std::unique_ptr<tinyrpc::Acceptor> acceptor_;
    ::tinyrpc::net::internal::AcceptDispatcher accept_dispatcher_{1};
    // Resolved in start() from the two accept options; the accept path reads it instead of
    // deciding per connection which rule applies.
    AcceptMode accept_mode_ = AcceptMode::ROUND_ROBIN;
    // Accepts where the scored placement was compared with round robin, and how many of those
    // differed. The accept thread is the only writer; the scrape reads them and keeps the
    // published values beside them, because the registry takes deltas.
    std::atomic<std::uint64_t> accept_comparisons_{0};
    std::atomic<std::uint64_t> accept_divergences_{0};
    mutable std::atomic<std::uint64_t> published_accept_comparisons_{0};
    mutable std::atomic<std::uint64_t> published_accept_divergences_{0};
    std::vector<Endpoint> endpoints_;
    std::vector<std::thread> threads_;
    // Created in start() and stopped before the reactors: a completion that is
    // still queued on a worker must find a running reactor to land on.
    //
    // Both tables are visited by reactor threads while they dispatch and emptied by stop() on
    // whichever thread called it, which is why they are shared ownership behind a mutex rather
    // than unique ownership in the open. A dispatch that has found its pool keeps it alive to
    // the end of the submit, so emptying the table cancels new work and never pulls a pool out
    // from under work that is already being handed to it; the mutex covers the visit itself,
    // because in the external reactor mode the caller drives the reactors and the server cannot
    // order the clear after their last read.
    std::shared_ptr<ThreadPool> workers_;
    // Populated only for the services named in Options::service_workers, and only after
    // start() validated the table. A service that is registered but not isolated keeps using
    // workers_.
    std::unordered_map<std::string, std::shared_ptr<ThreadPool>> service_pools_;
    // Guards both of the tables above. Never taken while pool_metrics_mutex_ is held, so a
    // scrape that visits the pools cannot deadlock against a stop that empties them.
    mutable std::mutex pools_mutex_;
    // Guards the last published refusal count per service pool. Written by whichever
    // thread serves the admin scrape, so it is not reactor state.
    mutable std::mutex pool_metrics_mutex_;
    mutable std::map<std::string, std::uint64_t> published_pool_rejected_;
    // Stream sends that waited for window credit. A stream bumps the first from a worker
    // thread; the scrape publishes the delta and records it in the second.
    mutable std::atomic<std::uint64_t> window_stalls_{0};
    mutable std::atomic<std::uint64_t> published_window_stalls_{0};
    mutable std::atomic<std::uint64_t> published_checksum_mismatches_{0};

    mutable std::mutex handlers_mutex_;  // writers only
    std::shared_ptr<const ServiceTable> handlers_owner_;
    std::atomic<const ServiceTable*> handlers_ptr_{nullptr};
    std::vector<std::shared_ptr<const ServiceTable>> retired_;
    std::atomic<metrics::Registry*> metrics_{nullptr};
    std::atomic<bool> draining_{false};
    std::atomic<bool> shutdown_started_{false};
    // Async requests in flight, per connection. Written by the reactor that dispatched
    // them and by the worker completion, so the map has a mutex of its own rather than
    // riding on the handler table's.
    mutable std::mutex inflight_mutex_;
    std::unordered_map<const ConnectionManager*, InflightByConnection> inflight_;
    // Open streams, per connection, held strongly because the registry is what keeps a
    // stream alive while its handler is parked between messages. Guarded separately from
    // the inflight table: a stream lives for as long as its handler runs, and the two are
    // updated from different places.
    mutable std::mutex streams_mutex_;
    std::unordered_map<std::uint64_t,
                       std::unordered_map<std::uint64_t, std::shared_ptr<ServerStream::State>>>
        streams_;
    // Set once the registry has been swept for a shutdown, under streams_mutex_ so that a
    // START racing that sweep is refused rather than registered into the emptied table.
    // Without it a stream could be admitted between the sweep and the pool join, and its
    // handler would then park in recv() with nothing left to fail it.
    bool streams_closed_ = false;
    // Streams a transport handed over instead of a codec connection: the HTTP/2 bridge owns the
    // stream, so there is no connection id to file it under, but a shutdown still has to be able
    // to fail it. Kept apart from streams_ rather than under a sentinel key, so that a connection
    // whose id happens to be that value cannot be swept by accident.
    std::vector<std::shared_ptr<ServerStream::State>> handed_over_;
    // Copied out of Options at construction: the chain is read on every request and
    // never mutated afterwards, so a request pays a vector walk and no lock.
    InterceptorChain interceptors_;
    // Built here, not read from Options, so the buckets live exactly as long as the server
    // that admits against them. Null when the corresponding option is off, which is also how
    // a scrape tells "not wired" from "wired and idle".
    std::shared_ptr<governance::PeerRateLimiter> peer_limiter_;
    std::shared_ptr<governance::IdentityRateLimiter> identity_limiter_;
    std::shared_ptr<ConcurrencyLimiter> method_quota_;
    // One gate per repeating diagnostic, so a window rolls up the subject it names rather than
    // whatever happened to be nearby. Members rather than locals because the window must outlive
    // the request: it ends when the server does, and the destructor reports the tail.
    log::IntervalLogGate refused_request_log_{"refused request"};
    log::IntervalLogGate stream_budget_log_{"stream over its byte budget"};
    log::IntervalLogGate edge_quota_log_{"edge policy refused a request"};
    log::IntervalLogGate stream_backlog_log_{"stream too far behind"};
    // A stream ends on whichever worker ran it, and an operator may replace the sink at
    // runtime; a short mutex is enough for both and this is not a per message path.
    mutable std::mutex stream_audit_mutex_;
    std::shared_ptr<audit::Sink> stream_audit_;
};

TINYRPC_CORE_INLINE RpcServer::Options server_only_connections(
    ConnectionManager::Options connections) {
    RpcServer::Options options;
    options.connections = std::move(connections);
    return options;
}
}  // namespace detail

TINYRPC_CORE_INLINE RpcServer::RpcServer(Reactor& reactor, ConnectionManager::Options options)
    : RpcServer(reactor, detail::server_only_connections(std::move(options))) {}
TINYRPC_CORE_INLINE RpcServer::RpcServer(Reactor& reactor, Options options)
    : core_(std::make_shared<detail::RpcServerCore>(reactor, std::move(options))) {}
TINYRPC_CORE_INLINE RpcServer::RpcServer(std::size_t reactor_count,
                                         ConnectionManager::Options options)
    : RpcServer(reactor_count, detail::server_only_connections(std::move(options))) {}
TINYRPC_CORE_INLINE RpcServer::RpcServer(std::size_t reactor_count, Options options)
    : core_(std::make_shared<detail::RpcServerCore>(reactor_count, std::move(options))) {}
TINYRPC_CORE_INLINE RpcServer::~RpcServer() {
    if (core_ != nullptr) {
        core_->stop();
    }
}
TINYRPC_CORE_INLINE Expected<void> RpcServer::register_service(std::string name, Handler handler) {
    return core_->register_service(std::move(name), std::move(handler));
}
TINYRPC_CORE_INLINE Expected<void> RpcServer::register_async_service(std::string name,
                                                                     AsyncHandler handler) {
    return core_->register_async_service(std::move(name), std::move(handler));
}
TINYRPC_CORE_INLINE Expected<void> RpcServer::register_stream_service(std::string name,
                                                                      StreamHandler handler) {
    return core_->register_stream_service(std::move(name), std::move(handler));
}
TINYRPC_CORE_INLINE Expected<void> RpcServer::register_in_place_service(std::string name,
                                                                        InPlaceHandler handler) {
    return core_->register_in_place_service(std::move(name), std::move(handler));
}
TINYRPC_CORE_INLINE Expected<void> RpcServer::register_mixed_service(std::string name,
                                                                     Handler handler,
                                                                     StreamHandler stream_handler) {
    return core_->register_mixed_service(std::move(name), std::move(handler),
                                         std::move(stream_handler));
}
TINYRPC_CORE_INLINE Expected<void> RpcServer::register_mixed_service(std::string name,
                                                                     InPlaceHandler handler,
                                                                     StreamHandler stream_handler) {
    return core_->register_mixed_service(std::move(name), std::move(handler),
                                         std::move(stream_handler));
}
TINYRPC_CORE_INLINE std::vector<std::string> RpcServer::service_names() const {
    return core_->service_names();
}
TINYRPC_CORE_INLINE Expected<Buffer> RpcServer::invoke_unary(std::string_view service,
                                                             std::string_view method,
                                                             BufferView request,
                                                             codec::FrameMetadata metadata,
                                                             CallHeaders headers) {
    return core_->invoke_unary(service, method, request, std::move(metadata), headers);
}
TINYRPC_CORE_INLINE Expected<void> RpcServer::invoke_unary_into(std::string_view service,
                                                                std::string_view method,
                                                                BufferView request, Buffer& out,
                                                                codec::FrameMetadata metadata,
                                                                CallHeaders headers) {
    return core_->invoke_unary_into(service, method, request, out, std::move(metadata), headers);
}
TINYRPC_CORE_INLINE Expected<void> RpcServer::invoke_stream(
    std::string_view service, std::string_view method,
    std::shared_ptr<idl::MessageStream> transport, codec::FrameMetadata metadata) {
    return core_->invoke_stream(service, method, std::move(transport), std::move(metadata));
}
TINYRPC_CORE_INLINE Expected<void> RpcServer::start(std::string_view ip, std::uint16_t port) {
    return core_->start(ip, port);
}
TINYRPC_CORE_INLINE Expected<void> RpcServer::start_workers() {
    return core_->start_workers();
}
TINYRPC_CORE_INLINE Expected<void> RpcServer::validate_service_workers() const {
    return core_->validate_service_workers();
}
TINYRPC_CORE_INLINE Expected<void> RpcServer::start_service_pools() {
    return core_->start_service_pools();
}
TINYRPC_CORE_INLINE ThreadPool* RpcServer::workers_for(std::string_view service) const {
    // Borrowed for as long as the caller keeps the server: the pool is owned by the server, and
    // this accessor exists to look at one (a test blocks its queue), not to keep one alive.
    return core_->pool_for(service).get();
}
TINYRPC_CORE_INLINE void RpcServer::start_background() {
    core_->start_background();
}
TINYRPC_CORE_INLINE void RpcServer::stop() {
    core_->stop();
}
TINYRPC_CORE_INLINE void RpcServer::shutdown(std::chrono::milliseconds grace) {
    core_->shutdown(grace);
}
TINYRPC_CORE_INLINE bool RpcServer::draining() const noexcept {
    return core_->draining();
}
TINYRPC_CORE_INLINE std::uint32_t RpcServer::inflight_requests() const noexcept {
    return core_->inflight_requests();
}
TINYRPC_CORE_INLINE std::uint16_t RpcServer::port() const noexcept {
    return core_->port();
}
TINYRPC_CORE_INLINE std::size_t RpcServer::service_count() const noexcept {
    return core_->service_count();
}
TINYRPC_CORE_INLINE std::size_t RpcServer::reactor_count() const noexcept {
    return core_->reactor_count();
}
TINYRPC_CORE_INLINE std::uint64_t RpcServer::request_count() const noexcept {
    return core_->request_count();
}
TINYRPC_CORE_INLINE std::uint64_t RpcServer::failure_count() const noexcept {
    return core_->failure_count();
}
TINYRPC_CORE_INLINE void RpcServer::set_metrics(metrics::Registry* registry) noexcept {
    core_->set_metrics(registry);
}
TINYRPC_CORE_INLINE void RpcServer::set_stream_audit_sink(audit::Sink sink) {
    core_->set_stream_audit_sink(std::move(sink));
}
TINYRPC_CORE_INLINE void RpcServer::publish_metrics(metrics::Registry& registry) const {
    core_->publish_metrics(registry);
}
TINYRPC_CORE_INLINE void RpcServer::publish_pool_metrics(metrics::Registry& registry) const {
    core_->publish_pool_metrics(registry);
}
TINYRPC_CORE_INLINE std::shared_ptr<governance::PeerRateLimiter> RpcServer::peer_limiter()
    const noexcept {
    return core_->peer_limiter();
}
TINYRPC_CORE_INLINE std::shared_ptr<governance::IdentityRateLimiter> RpcServer::identity_limiter()
    const noexcept {
    return core_->identity_limiter();
}
TINYRPC_CORE_INLINE std::shared_ptr<ConcurrencyLimiter> RpcServer::method_quota_limiter()
    const noexcept {
    return core_->method_quota_limiter();
}
TINYRPC_CORE_INLINE ConnectionManager* RpcServer::connections() noexcept {
    return core_->connections();
}
TINYRPC_CORE_INLINE std::uint64_t RpcServer::accepted_count(std::size_t index) const noexcept {
    return core_->accepted_count(index);
}
TINYRPC_CORE_INLINE std::uint64_t RpcServer::accepted_count() const noexcept {
    return core_->accepted_count();
}
TINYRPC_CORE_INLINE std::uint64_t RpcServer::accept_comparisons() const noexcept {
    return core_->accept_comparisons();
}
TINYRPC_CORE_INLINE std::uint64_t RpcServer::accept_divergences() const noexcept {
    return core_->accept_divergences();
}

// NOLINTEND(misc-definitions-in-headers)
}  // namespace tinyrpc::rpc
