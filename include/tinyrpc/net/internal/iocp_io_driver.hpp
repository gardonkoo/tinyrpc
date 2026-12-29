#ifndef TINYRPC_NET_IOCP_IO_DRIVER_HPP
#define TINYRPC_NET_IOCP_IO_DRIVER_HPP

#include "tinyrpc/net/internal/io_backend.hpp"

#if defined(TINYRPC_IO_IOCP)

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/internal/iocp_driver.hpp"

#if defined(TINYRPC_IO_WINSOCK)
// Temporary: names the step each completion takes on the driver.
#define TINYRPC_IOCP_TRACE(...)                                      \
    do {                                                             \
        std::fprintf(stderr, "[IOCP %lld] ", iocp_trace_stamp_ms()); \
        std::fprintf(stderr, __VA_ARGS__);                           \
    } while (false)
#else
#define TINYRPC_IOCP_TRACE(...) ((void)0)
#endif
#include "tinyrpc/net/internal/iocp_event_loop.hpp"
#include "tinyrpc/net/internal/socket_error.hpp"
#include "tinyrpc/net/internal/tls_socket_io_hook.hpp"
#include "tinyrpc/net/io_driver.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc::net::internal {

// Temporary: every trace carries a monotonic stamp, so a stage that stalls shows up as a gap
// between two lines rather than as an absence we have to guess at.
inline long long iocp_trace_stamp_ms() {
    return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now().time_since_epoch())
                                      .count());
}

// Completion-backed IoDriver for native Windows.
//
// Every socket operation is issued through IocpCompletionDriver. Accepted
// connections are prepared by AcceptEx and handed to the upper layer when the
// kernel reports the completion. Reads keep one WSARecv outstanding per socket
// and expose the completed bytes through the synchronous IoDriver::read seam;
// writes are copied into a bounded driver queue because IoDriver::write reports
// bytes accepted, not bytes already on the wire. A completion therefore drives
// the Connection state machine through the same handler callbacks a readiness
// reactor would use, without falling back to WSAPoll.
class IocpIoDriver final : public IoDriver {
public:
    explicit IocpIoDriver(IocpEventLoop& loop) : loop_(&loop), completion_(loop) {}

    ~IocpIoDriver() override {
        for (auto& entry : timers_) {
            if (entry.second.timer_id != INVALID_TIMER_ID) {
                loop_->cancel_timer(entry.second.timer_id);
            }
        }
        timers_.clear();
        std::vector<std::shared_ptr<SocketState>> states;
        states.reserve(sockets_.size());
        for (auto& entry : sockets_) {
            states.push_back(std::move(entry.second));
        }
        sockets_.clear();
        for (auto& state : states) {
            state->registered = false;
            state->handler = nullptr;
            if (state->read_pending) {
                completion_.cancel(state->read_request);
            }
            if (state->write_pending) {
                completion_.cancel(state->write_request);
            }
            if (state->accept_pending) {
                completion_.cancel(state->accept_request);
            }
            if (state->connect_pending) {
                completion_.cancel(state->connect_request);
            }
        }
    }

    IocpIoDriver(const IocpIoDriver&) = delete;
    IocpIoDriver& operator=(const IocpIoDriver&) = delete;

    IoResult read(Transport& transport, MutableBufferView destination) override {
        return read_impl(transport, destination, true);
    }

    // A handler that receives a socket another handler registered (ProtocolMux -> HttpServer
    // or Http2Server) can be dispatched for a completion whose bytes are already in the old
    // SocketState. Drain those bytes without arming a fresh WSARecv: remove() is about to
    // cancel pending requests, and starting one here would risk losing its completion.
    IoResult read_buffered(Transport& transport, MutableBufferView destination) override {
        return read_impl(transport, destination, false);
    }

    IoResult write(Transport& transport, BufferView source) override {
        if (transport.uses_driver_socket_io()) {
            return write_tls_transport(transport, source);
        }
        if (source.empty()) {
            return IoResult::success(0);
        }
        return append_write(transport.fd(), &source, 1, source.size());
    }

    IoResult write_scatter(Transport& transport, const BufferView* parts,
                           std::size_t count) override {
        if (parts == nullptr && count != 0) {
            return IoResult::status_only(IoStatus::FAILED);
        }
        if (transport.uses_driver_socket_io()) {
            return write_scatter_tls_transport(transport, parts, count);
        }
        std::size_t total = 0;
        for (std::size_t index = 0; index < count; ++index) {
            total += parts[index].size();
        }
        if (total == 0) {
            return IoResult::success(0);
        }
        return append_write(transport.fd(), parts, count, total);
    }

    IoResult accept(NativeSocket listener, FdGuard& accepted) override {
        const std::shared_ptr<SocketState> state = find_state(listener);
        if (!state || !state->registered || !state->listener) {
            return IoResult::status_only(IoStatus::FAILED);
        }
        if (state->accept_error) {
            return IoResult::status_only(IoStatus::FAILED);
        }
        if (!state->accept_queue.empty()) {
            accepted = std::move(state->accept_queue.front());
            state->accept_queue.pop_front();
            return IoResult::success(1);
        }
        (void)arm_accept(state);
        return IoResult::status_only(IoStatus::WOULD_BLOCK);
    }

    IoResult connect(NativeSocket fd, const SocketAddress& address) override {
        const std::shared_ptr<SocketState> state = find_state(fd);
        if (!state || !state->registered || state->listener || address.length == 0) {
            return IoResult::status_only(IoStatus::FAILED);
        }
        if (state->connect_started) {
            // One connect per descriptor: re-issuing would restart a handshake the caller is
            // already waiting for, and the verdict it is owed would never be reported.
            return IoResult::status_only(IoStatus::FAILED);
        }
        const Expected<void> bound = bind_for_connect(fd, address.family());
        if (!bound.has_value()) {
            return IoResult::status_only(IoStatus::FAILED);
        }
        const std::weak_ptr<SocketState> weak = state;
        state->connect_started = true;
        state->connect_pending = true;
        state->connect_request.set_callback([this, weak](std::uint32_t /*bytes*/, ErrorCode error) {
            on_connect_complete(weak, error);
        });
        const Expected<void> started = completion_.start_connect(
            fd, address.sockaddr_ptr(), static_cast<int>(address.length), state->connect_request);
        if (!started.has_value()) {
            // ConnectEx can refuse a target without going pending (a loopback port that nothing
            // listens on does this). The handler still learns "failed" now, and it learns why
            // through IoResult::error, which is the seam's channel for the platform's number.
            state->connect_started = false;
            state->connect_pending = false;
            IoResult failed = IoResult::status_only(IoStatus::FAILED);
            failed.error = state->connect_request.platform_error();
            return failed;
        }
        return IoResult::status_only(IoStatus::WOULD_BLOCK);
    }

    IoResult connect_settled(NativeSocket fd) override {
        const std::shared_ptr<SocketState> state = find_state(fd);
        if (!state || !state->registered || !state->connect_started) {
            return IoResult::status_only(IoStatus::FAILED);
        }
        if (state->connect_pending) {
            return IoResult::status_only(IoStatus::WOULD_BLOCK);
        }
        IoResult settled = IoResult::status_only(state->connect_status);
        settled.error = state->connect_status == IoStatus::OK ? 0 : state->connect_socket_error;
        return settled;
    }

    Expected<void> add(NativeSocket fd, EventHandler* handler, EventMask events) override {
        if (!is_valid_native_socket(fd) || handler == nullptr) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        const auto existing = sockets_.find(fd);
        if (existing != sockets_.end()) {
            existing->second->handler = handler;
            return modify(fd, events);
        }
        const Expected<void> attached = completion_.attach(fd, IOCP_SOCKET_COMPLETION_KEY);
        if (!attached.has_value()) {
            // A descriptor handed over between handlers (ProtocolMux -> HttpServer or
            // Http2Server) is removed and re-added while the socket stays open. Its
            // completion-port association survives remove(), and CreateIoCompletionPort
            // refuses to attach the same socket twice. Re-registering it under a fresh
            // state is enough: completions still arrive on this port.
            const bool already_attached = attached.error() == ErrorCode::ALREADY_EXISTS &&
                                          attached_sockets_.find(fd) != attached_sockets_.end();
            if (!already_attached) {
                return attached;
            }
        } else {
            attached_sockets_.insert(fd);
        }
        auto state = std::make_shared<SocketState>();
        state->fd = fd;
        state->handler = handler;
        state->events = events;
        state->listener = socket_is_listener(fd);
        sockets_.emplace(fd, state);
        if (state->listener) {
            if (has_event(events, EventMask::READABLE)) {
                const Expected<void> armed = arm_accept(state);
                if (!armed.has_value()) {
                    sockets_.erase(fd);
                    return armed;
                }
            }
        } else if (has_event(events, EventMask::READABLE) || has_event(events, EventMask::HANGUP)) {
            const Expected<void> armed = arm_read(state);
            if (!armed.has_value()) {
                sockets_.erase(fd);
                return armed;
            }
        }
        return make_ok();
    }

    Expected<void> modify(NativeSocket fd, EventMask events) override {
        if (!is_valid_native_socket(fd)) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        const std::shared_ptr<SocketState> state = find_state(fd);
        if (!state || !state->registered) {
            return ErrorCode::NOT_FOUND;
        }
        state->events = events;
        if (state->listener) {
            if (has_event(events, EventMask::READABLE)) {
                if (!state->accept_queue.empty()) {
                    dispatch_read(state);
                } else {
                    const Expected<void> armed = arm_accept(state);
                    if (!armed.has_value()) {
                        return armed;
                    }
                }
            }
            return make_ok();
        }
        if (has_event(events, EventMask::READABLE)) {
            if (state->read_status != ReadStatus::NONE) {
                dispatch_read(state);
            } else if (!state->read_pending) {
                const Expected<void> armed = arm_read(state);
                if (!armed.has_value()) {
                    return armed;
                }
            }
        } else if (has_event(events, EventMask::HANGUP) && !state->read_pending &&
                   state->read_status == ReadStatus::NONE) {
            const Expected<void> armed = arm_read(state);
            if (!armed.has_value()) {
                return armed;
            }
        }
        return make_ok();
    }

    Expected<void> remove(NativeSocket fd) override {
        const auto iterator = sockets_.find(fd);
        if (iterator == sockets_.end()) {
            return make_ok();
        }
        const std::shared_ptr<SocketState> state = iterator->second;
        sockets_.erase(iterator);
        state->registered = false;
        state->handler = nullptr;
        if (state->read_pending) {
            completion_.cancel(state->read_request);
        }
        if (state->write_pending) {
            completion_.cancel(state->write_request);
        }
        if (state->accept_pending) {
            completion_.cancel(state->accept_request);
        }
        if (state->connect_pending) {
            completion_.cancel(state->connect_request);
        }
        return make_ok();
    }

    Expected<void> add_timer(EventHandler* handler, std::uint32_t interval_ms) override {
        if (handler == nullptr || interval_ms == 0 || loop_ == nullptr || !loop_->is_open()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (timers_.find(handler) != timers_.end()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        TimerState entry;
        entry.handler = handler;
        entry.interval_ms = interval_ms;
        timers_.emplace(handler, entry);
        return schedule_timer(handler);
    }

    void remove_timer(EventHandler* handler) override {
        const auto iterator = timers_.find(handler);
        if (iterator == timers_.end()) {
            return;
        }
        const TimerId id = iterator->second.timer_id;
        timers_.erase(iterator);
        if (id != INVALID_TIMER_ID && loop_ != nullptr) {
            loop_->cancel_timer(id);
        }
    }

    void post(std::function<void()> task) override {
        if (loop_ != nullptr) {
            loop_->post(std::move(task));
        }
    }

private:
    static constexpr ULONG_PTR IOCP_SOCKET_COMPLETION_KEY = 1;
    static constexpr std::size_t WRITE_QUEUE_LIMIT = CONNECTION_MAX_WRITE_BACKLOG_SIZE;

    enum class ReadStatus : std::uint8_t {
        NONE = 0,
        DATA,
        PEER_CLOSED,
        FAILED,
    };

    struct ReadBuffer {
        explicit ReadBuffer(std::size_t size) : bytes(size) {}
        std::vector<char> bytes;
    };

    struct WriteBuffer {
        std::vector<char> bytes;
        std::size_t offset = 0;
    };

    struct AcceptBuffer {
        AcceptBuffer() : bytes(2U * (sizeof(sockaddr_storage) + IOCP_ACCEPT_ADDRESS_PADDING)) {}
        SocketHandle socket;
        std::vector<char> bytes;
    };

    struct SocketState {
        NativeSocket fd = INVALID_NATIVE_SOCKET;
        EventHandler* handler = nullptr;
        EventMask events = EventMask::NONE;
        bool listener = false;
        bool registered = true;
        bool in_callback = false;

        std::shared_ptr<ReadBuffer> read_buffer;
        std::size_t read_bytes = 0;
        std::size_t read_offset = 0;
        ReadStatus read_status = ReadStatus::NONE;
        bool read_pending = false;
        IoRequest read_request;

        std::vector<char> pending_write;
        std::shared_ptr<WriteBuffer> active_write;
        bool write_pending = false;
        bool write_error = false;
        IoRequest write_request;

        std::deque<FdGuard> accept_queue;
        std::shared_ptr<AcceptBuffer> accept_buffer;
        bool accept_pending = false;
        bool accept_error = false;
        IoRequest accept_request;

        // A connect is one ConnectEx: armed once, settled by its completion, and answered to
        // the handler through the writability callback a readiness reactor would use.
        bool connect_started = false;
        bool connect_pending = false;
        IoStatus connect_status = IoStatus::WOULD_BLOCK;
        // The platform's own code behind that verdict (a WSA code), kept because IoStatus alone
        // says only "failed" and a caller has to tell a refused port from an unreachable host.
        // 0 when the failure never reached a socket call.
        int connect_socket_error = 0;
        IoRequest connect_request;
    };

    struct TimerState {
        EventHandler* handler = nullptr;
        std::uint32_t interval_ms = 0;
        TimerId timer_id = INVALID_TIMER_ID;
    };

    static bool socket_is_listener(NativeSocket fd) noexcept {
        int accepting = 0;
        int length = static_cast<int>(sizeof(accepting));
        if (::getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, reinterpret_cast<char*>(&accepting),
                         &length) != 0) {
            return false;
        }
        return accepting != 0;
    }

    std::shared_ptr<SocketState> find_state(NativeSocket fd) const {
        const auto iterator = sockets_.find(fd);
        if (iterator == sockets_.end()) {
            return nullptr;
        }
        return iterator->second;
    }

    // ConnectEx only completes on a bound socket, and a client that named no local address
    // still has to pick one: wildcard port 0 lets the kernel choose, which is what an unbound
    // connect() does on POSIX. bind_socket() is not reused because its options exist for
    // listeners (exclusive use on Windows), not for an outgoing socket.
    static Expected<void> bind_for_connect(NativeSocket fd, int family) {
        sockaddr_storage storage{};
        SocketLength length = 0;
        if (family == AF_INET) {
            auto* local = reinterpret_cast<sockaddr_in*>(&storage);
            local->sin_family = AF_INET;
            local->sin_addr.s_addr = htonl(INADDR_ANY);
            local->sin_port = 0;
            length = static_cast<SocketLength>(sizeof(sockaddr_in));
        } else if (family == AF_INET6) {
            auto* local = reinterpret_cast<sockaddr_in6*>(&storage);
            local->sin6_family = AF_INET6;
            local->sin6_addr = in6addr_any;
            local->sin6_port = 0;
            length = static_cast<SocketLength>(sizeof(sockaddr_in6));
        } else {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (::bind(fd, reinterpret_cast<const sockaddr*>(&storage), static_cast<int>(length)) !=
            0) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        return make_ok();
    }

    struct TlsHookContext {
        IocpIoDriver* driver = nullptr;
        SocketState* state = nullptr;
    };

    static std::ptrdiff_t tls_hook_recv(void* context, std::uint8_t* destination,
                                        std::size_t capacity) noexcept {
        auto* hook = static_cast<TlsHookContext*>(context);
        SocketState& state = *hook->state;
        if (state.read_status == ReadStatus::DATA) {
            const std::size_t available = state.read_bytes - state.read_offset;
            const std::size_t copied = std::min(available, capacity);
            if (copied > 0 && state.read_buffer != nullptr) {
                std::memcpy(destination, state.read_buffer->bytes.data() + state.read_offset,
                            copied);
                state.read_offset += copied;
            }
            if (state.read_offset == state.read_bytes) {
                state.read_status = ReadStatus::NONE;
                state.read_bytes = 0;
                state.read_offset = 0;
            }
            return static_cast<std::ptrdiff_t>(copied);
        }
        if (state.read_status == ReadStatus::PEER_CLOSED) {
            return 0;
        }
        if (state.read_status == ReadStatus::FAILED) {
            errno = ECONNRESET;
            return -1;
        }
        errno = EAGAIN;
        return -1;
    }

    static std::ptrdiff_t tls_hook_send(void* context, const std::uint8_t* source,
                                        std::size_t length) noexcept {
        auto* hook = static_cast<TlsHookContext*>(context);
        if (length == 0) {
            return 0;
        }
        const BufferView view(source, length);
        const IoResult sent = hook->driver->append_write(hook->state->fd, &view, 1, length);
        if (sent.ok()) {
            return sent.bytes;
        }
        if (sent.would_block()) {
            errno = EAGAIN;
            return -1;
        }
        errno = EIO;
        return -1;
    }

    static IoResult classify_transport_errno() noexcept {
        const int code = errno;
        if (code == EINTR) {
            return IoResult::status_only(IoStatus::INTERRUPTED);
        }
        if (code == EAGAIN || code == EWOULDBLOCK || code == EINPROGRESS) {
            return IoResult::status_only(IoStatus::WOULD_BLOCK);
        }
        if (code == ECONNRESET || code == ECONNABORTED || code == EPIPE || code == ENOTCONN) {
            return IoResult::status_only(IoStatus::PEER_CLOSED);
        }
        return IoResult::status_only(IoStatus::FAILED);
    }

    static IoResult classify_transport_write(std::ptrdiff_t accepted) noexcept {
        if (accepted > 0) {
            return IoResult::success(accepted);
        }
        if (accepted == 0) {
            if (errno == EINTR) {
                return IoResult::status_only(IoStatus::INTERRUPTED);
            }
            return IoResult::success(0);
        }
        return classify_transport_errno();
    }

    IoResult read_tls_transport(Transport& transport, const std::shared_ptr<SocketState>& state,
                                MutableBufferView destination, bool arm_when_empty) {
        if (arm_when_empty && state->read_status == ReadStatus::NONE && !state->read_pending) {
            const Expected<void> armed = arm_read(state);
            if (!armed.has_value()) {
                return IoResult::status_only(IoStatus::FAILED);
            }
        }
        TlsHookContext context{this, state.get()};
        const TlsSocketIoHook hook{static_cast<std::uintptr_t>(state->fd), &tls_hook_recv,
                                   &tls_hook_send, &context};
        const TlsSocketIoHookScope scope(hook);
        errno = 0;
        const std::ptrdiff_t received = transport.read(destination);
        if (received > 0) {
            return IoResult::success(received);
        }
        if (received == 0) {
            return IoResult::status_only(IoStatus::PEER_CLOSED);
        }
        return classify_transport_errno();
    }

    IoResult read_impl(Transport& transport, MutableBufferView destination, bool arm_when_empty) {
        const std::shared_ptr<SocketState> state = find_state(transport.fd());
        if (!state || !state->registered || state->listener) {
            return IoResult::status_only(IoStatus::FAILED);
        }
        if (transport.uses_driver_socket_io()) {
            return read_tls_transport(transport, state, destination, arm_when_empty);
        }
        if (state->read_status == ReadStatus::DATA) {
            const std::size_t available = state->read_bytes - state->read_offset;
            if (destination.empty()) {
                return IoResult::success(0);
            }
            const std::size_t copied = std::min(available, destination.size());
            if (copied > 0 && state->read_buffer != nullptr) {
                std::memcpy(destination.data(),
                            state->read_buffer->bytes.data() + state->read_offset, copied);
                state->read_offset += copied;
            }
            if (state->read_offset == state->read_bytes) {
                state->read_status = ReadStatus::NONE;
                state->read_bytes = 0;
                state->read_offset = 0;
                if (arm_when_empty) {
                    (void)arm_read(state);
                }
            }
            return IoResult::success(static_cast<std::ptrdiff_t>(copied));
        }
        if (state->read_status == ReadStatus::PEER_CLOSED) {
            return IoResult::status_only(IoStatus::PEER_CLOSED);
        }
        if (state->read_status == ReadStatus::FAILED) {
            return IoResult::status_only(IoStatus::FAILED);
        }
        if (arm_when_empty) {
            (void)arm_read(state);
        }
        return IoResult::status_only(IoStatus::WOULD_BLOCK);
    }

    IoResult write_tls_transport(Transport& transport, BufferView source) {
        const std::shared_ptr<SocketState> state = find_state(transport.fd());
        if (!state || !state->registered || state->listener) {
            return IoResult::status_only(IoStatus::FAILED);
        }
        if (state->write_error) {
            return IoResult::status_only(IoStatus::FAILED);
        }
        TlsHookContext context{this, state.get()};
        const TlsSocketIoHook hook{static_cast<std::uintptr_t>(state->fd), &tls_hook_recv,
                                   &tls_hook_send, &context};
        const TlsSocketIoHookScope scope(hook);
        errno = 0;
        const std::ptrdiff_t accepted = transport.write(source);
        return classify_transport_write(accepted);
    }

    IoResult write_scatter_tls_transport(Transport& transport, const BufferView* parts,
                                         std::size_t count) {
        const std::shared_ptr<SocketState> state = find_state(transport.fd());
        if (!state || !state->registered || state->listener) {
            return IoResult::status_only(IoStatus::FAILED);
        }
        if (state->write_error) {
            return IoResult::status_only(IoStatus::FAILED);
        }
        TlsHookContext context{this, state.get()};
        const TlsSocketIoHook hook{static_cast<std::uintptr_t>(state->fd), &tls_hook_recv,
                                   &tls_hook_send, &context};
        const TlsSocketIoHookScope scope(hook);
        errno = 0;
        const std::ptrdiff_t accepted = transport.write_scatter(parts, count);
        return classify_transport_write(accepted);
    }

    static std::size_t queued_write_bytes(const SocketState& state) noexcept {
        std::size_t total = state.pending_write.size();
        if (state.active_write != nullptr) {
            total += state.active_write->bytes.size() - state.active_write->offset;
        }
        return total;
    }

    IoResult append_write(NativeSocket fd, const BufferView* parts, std::size_t count,
                          std::size_t total) {
        const std::shared_ptr<SocketState> state = find_state(fd);
        if (!state || !state->registered || state->listener) {
            return IoResult::status_only(IoStatus::FAILED);
        }
        if (state->write_error) {
            return IoResult::status_only(IoStatus::FAILED);
        }
        const std::size_t queued = queued_write_bytes(*state);
        if (total > WRITE_QUEUE_LIMIT || queued > WRITE_QUEUE_LIMIT - total) {
            return IoResult::status_only(IoStatus::WOULD_BLOCK);
        }
        std::size_t index = 0;
        std::size_t part_offset = 0;
        if (queued == 0) {
            // Push bytes straight onto the wire while the socket takes them. Small
            // replies and GOAWAY frames land synchronously, so a caller that closes
            // right after writing does not cancel its own last write.
            while (index < count) {
                const BufferView part = parts[index];
                if (part_offset >= part.size()) {
                    ++index;
                    part_offset = 0;
                    continue;
                }
                const char* data = reinterpret_cast<const char*>(part.data()) + part_offset;
                const std::size_t remaining = part.size() - part_offset;
                const int chunk = remaining > static_cast<std::size_t>(INT_MAX)
                                      ? INT_MAX
                                      : static_cast<int>(remaining);
                const int sent = ::send(fd, data, chunk, 0);
                if (sent > 0) {
                    part_offset += static_cast<std::size_t>(sent);
                    continue;
                }
                const int error = ::WSAGetLastError();
                if (sent == SOCKET_ERROR && (error == WSAEWOULDBLOCK || error == WSAEINTR)) {
                    break;
                }
                state->write_error = true;
                return IoResult::status_only(IoStatus::FAILED);
            }
            if (index >= count) {
                return IoResult::success(static_cast<std::ptrdiff_t>(total));
            }
        }
        for (; index < count; ++index) {
            const BufferView part = parts[index];
            const std::size_t skip = part_offset;
            part_offset = 0;
            if (skip >= part.size()) {
                continue;
            }
            const auto* begin = reinterpret_cast<const char*>(part.data()) + skip;
            state->pending_write.insert(state->pending_write.end(), begin,
                                        begin + (part.size() - skip));
        }
        const Expected<void> started = start_next_write(state);
        if (!started.has_value()) {
            state->pending_write.clear();
            state->write_error = true;
            return IoResult::status_only(IoStatus::FAILED);
        }
        return IoResult::success(static_cast<std::ptrdiff_t>(total));
    }

    Expected<void> arm_read(const std::shared_ptr<SocketState>& state) {
        if (!state || !state->registered || state->listener || state->read_pending ||
            state->read_status != ReadStatus::NONE) {
            return make_ok();
        }
        if (state->read_buffer == nullptr) {
            state->read_buffer = std::make_shared<ReadBuffer>(CONNECTION_READ_BUFFER_SIZE);
        }
        const std::shared_ptr<ReadBuffer> buffer = state->read_buffer;
        const std::weak_ptr<SocketState> weak = state;
        state->read_pending = true;
        state->read_request.set_callback(
            [this, weak, buffer](std::uint32_t bytes, ErrorCode error) {
                on_read_complete(weak, buffer, bytes, error);
            });
        const Expected<void> started = completion_.start_read(
            state->fd, buffer->bytes.data(), buffer->bytes.size(), state->read_request);
        if (!started.has_value()) {
            state->read_pending = false;
            return started;
        }
        return make_ok();
    }

    Expected<void> arm_active_write(const std::shared_ptr<SocketState>& state,
                                    const std::shared_ptr<WriteBuffer>& buffer) {
        if (!state || !state->registered || buffer == nullptr ||
            buffer->offset >= buffer->bytes.size()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        const std::weak_ptr<SocketState> weak = state;
        state->active_write = buffer;
        state->write_pending = true;
        state->write_request.set_callback(
            [this, weak, buffer](std::uint32_t bytes, ErrorCode error) {
                on_write_complete(weak, buffer, bytes, error);
            });
        const std::size_t remaining = buffer->bytes.size() - buffer->offset;
        const Expected<void> started = completion_.start_write(
            state->fd, buffer->bytes.data() + buffer->offset, remaining, state->write_request);
        if (!started.has_value()) {
            state->write_pending = false;
            state->active_write.reset();
            return started;
        }
        return make_ok();
    }

    Expected<void> start_next_write(const std::shared_ptr<SocketState>& state) {
        if (!state || !state->registered || state->write_pending || state->write_error) {
            return make_ok();
        }
        if (state->pending_write.empty()) {
            return make_ok();
        }
        auto buffer = std::make_shared<WriteBuffer>();
        buffer->bytes.swap(state->pending_write);
        state->pending_write.clear();
        return arm_active_write(state, buffer);
    }

    void on_read_complete(const std::weak_ptr<SocketState>& weak,
                          const std::shared_ptr<ReadBuffer>& buffer, std::uint32_t bytes,
                          ErrorCode error) {
        const std::shared_ptr<SocketState> state = weak.lock();
        if (!state || !state->registered || state->read_buffer != buffer) {
            return;
        }
        state->read_pending = false;
        if (error == ErrorCode::OK && bytes > 0) {
            state->read_status = ReadStatus::DATA;
            state->read_bytes = bytes;
            state->read_offset = 0;
        } else if (error == ErrorCode::OK || error == ErrorCode::CONNECTION_CLOSED) {
            state->read_status = ReadStatus::PEER_CLOSED;
            state->read_bytes = 0;
            state->read_offset = 0;
        } else {
            state->read_status = ReadStatus::FAILED;
            state->read_bytes = 0;
            state->read_offset = 0;
        }
        TINYRPC_IOCP_TRACE("read done bytes=%llu err=%d status=%d\n",
                           static_cast<unsigned long long>(bytes), static_cast<int>(error),
                           static_cast<int>(state->read_status));
        const bool readable = has_event(state->events, EventMask::READABLE);
        const bool hangup = has_event(state->events, EventMask::HANGUP);
        const bool deliver = (state->read_status == ReadStatus::DATA && readable) ||
                             (state->read_status != ReadStatus::DATA && (readable || hangup));
        if (deliver) {
            dispatch_read(state);
        }
    }

    void dispatch_read(const std::shared_ptr<SocketState>& state) {
        if (!state || !state->registered || state->handler == nullptr || state->in_callback) {
            return;
        }
        TINYRPC_IOCP_TRACE("dispatch read fd=%llu status=%d bytes=%llu\n",
                           static_cast<unsigned long long>(state->fd),
                           static_cast<int>(state->read_status),
                           static_cast<unsigned long long>(state->read_bytes));
        EventHandler* handler = state->handler;
        state->in_callback = true;
        const bool keep = handler->handle_read();
        TINYRPC_IOCP_TRACE("handle_read returned keep=%d\n", keep ? 1 : 0);
        if (!keep) {
            (void)remove(state->fd);
            return;
        }
        const std::shared_ptr<SocketState> current = find_state(state->fd);
        if (!current || current.get() != state.get()) {
            return;
        }
        current->in_callback = false;
        if (!current->registered) {
            return;
        }
        if (current->listener) {
            (void)arm_accept(current);
        } else if (current->read_status == ReadStatus::NONE && !current->read_pending &&
                   (has_event(current->events, EventMask::READABLE) ||
                    has_event(current->events, EventMask::HANGUP))) {
            (void)arm_read(current);
        }
        TINYRPC_IOCP_TRACE("after read status=%d pending=%d events=%d\n",
                           static_cast<int>(current->read_status), current->read_pending ? 1 : 0,
                           static_cast<int>(mask_bits(current->events)));
    }

    // A connect settles here, and the answer is delivered the way a readiness reactor would
    // deliver it: the handler is called for writability and asks connect_settled() for the
    // verdict, so both backends leave the state machine exactly one shape to handle.
    void on_connect_complete(const std::weak_ptr<SocketState>& weak, ErrorCode error) {
        const std::shared_ptr<SocketState> state = weak.lock();
        if (!state || !state->registered) {
            return;
        }
        state->connect_pending = false;
        state->connect_status = error == ErrorCode::OK ? IoStatus::OK : IoStatus::FAILED;
        state->connect_socket_error =
            error == ErrorCode::OK ? 0 : state->connect_request.platform_error();
        dispatch_connect(state);
    }

    void dispatch_connect(const std::shared_ptr<SocketState>& state) {
        if (!state || !state->registered || state->handler == nullptr || state->in_callback) {
            return;
        }
        if (!has_event(state->events, EventMask::WRITABLE)) {
            return;
        }
        EventHandler* handler = state->handler;
        state->in_callback = true;
        const bool keep = handler->handle_write();
        const std::shared_ptr<SocketState> current = find_state(state->fd);
        if (!current || current.get() != state.get()) {
            return;
        }
        current->in_callback = false;
        if (!keep) {
            (void)remove(current->fd);
        }
    }

    void on_write_complete(const std::weak_ptr<SocketState>& weak,
                           const std::shared_ptr<WriteBuffer>& buffer, std::uint32_t bytes,
                           ErrorCode error) {
        const std::shared_ptr<SocketState> state = weak.lock();
        if (!state || !state->registered || state->active_write != buffer) {
            return;
        }
        state->write_pending = false;
        TINYRPC_IOCP_TRACE("write done bytes=%llu err=%d offset=%llu total=%llu\n",
                           static_cast<unsigned long long>(bytes), static_cast<int>(error),
                           static_cast<unsigned long long>(buffer->offset),
                           static_cast<unsigned long long>(buffer->bytes.size()));
        const bool short_zero = bytes == 0 && buffer->offset < buffer->bytes.size();
        if (error != ErrorCode::OK || short_zero) {
            state->write_error = true;
            state->active_write.reset();
            dispatch_error(state);
            return;
        }
        buffer->offset += bytes;
        if (buffer->offset < buffer->bytes.size()) {
            const Expected<void> started = arm_active_write(state, buffer);
            if (!started.has_value()) {
                state->write_error = true;
                dispatch_error(state);
            }
            return;
        }
        state->active_write.reset();
        const Expected<void> started = start_next_write(state);
        if (!started.has_value()) {
            state->write_error = true;
            dispatch_error(state);
            return;
        }
        if (has_event(state->events, EventMask::WRITABLE) && !state->in_callback) {
            EventHandler* handler = state->handler;
            if (handler == nullptr) {
                return;
            }
            state->in_callback = true;
            const bool keep = handler->handle_write();
            if (!keep) {
                (void)remove(state->fd);
                return;
            }
            const std::shared_ptr<SocketState> current = find_state(state->fd);
            if (current && current.get() == state.get()) {
                current->in_callback = false;
            }
        }
    }

    Expected<void> arm_accept(const std::shared_ptr<SocketState>& state) {
        if (!state || !state->registered || !state->listener || state->accept_pending ||
            state->accept_error || !state->accept_queue.empty()) {
            return make_ok();
        }
        if (!has_event(state->events, EventMask::READABLE)) {
            return make_ok();
        }
        auto buffer = std::make_shared<AcceptBuffer>();
#if defined(TINYRPC_IO_IOCP)
        // AcceptEx needs the socket it completes into to carry the listener's family, so the
        // family is asked of the listener instead of assumed. This socket is not built through
        // create_tcp_socket() on purpose: it has to stay blocking until the operation completes,
        // and the accepted handle is switched to non-blocking when the kernel hands it back.
        const Expected<int> family = socket_family(state->fd);
        if (!family.has_value()) {
            return family.error();
        }
        const SOCKET accepted_fd = ::socket(family.value(), SOCK_STREAM, IPPROTO_TCP);
#else
        const NativeSocket accepted_fd = INVALID_NATIVE_SOCKET;
#endif
        if (!is_valid_native_socket(accepted_fd)) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        buffer->socket.reset(accepted_fd);
        state->accept_buffer = buffer;
        state->accept_pending = true;
        const std::weak_ptr<SocketState> weak = state;
        state->accept_request.set_callback(
            [this, weak, buffer](std::uint32_t bytes, ErrorCode error) {
                on_accept_complete(weak, buffer, bytes, error);
            });
        const Expected<void> started =
            completion_.start_accept(state->fd, buffer->socket.get(), buffer->bytes.data(),
                                     buffer->bytes.size(), state->accept_request);
        if (!started.has_value()) {
            state->accept_pending = false;
            state->accept_buffer.reset();
            return started;
        }
        return make_ok();
    }

    void on_accept_complete(const std::weak_ptr<SocketState>& weak,
                            const std::shared_ptr<AcceptBuffer>& buffer, std::uint32_t bytes,
                            ErrorCode error) {
        (void)bytes;
        const std::shared_ptr<SocketState> state = weak.lock();
        if (!state || !state->registered || !state->listener || state->accept_buffer != buffer) {
            return;
        }
        state->accept_pending = false;
        state->accept_buffer.reset();
        if (error != ErrorCode::OK || !buffer->socket.valid()) {
            state->accept_error = true;
            dispatch_error(state);
            return;
        }
        const NativeSocket accepted = buffer->socket.get();
        const NativeSocket context = state->fd;
        (void)::setsockopt(accepted, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT,
                           reinterpret_cast<const char*>(&context), sizeof(context));
        int nodelay = 1;
        (void)::setsockopt(accepted, IPPROTO_TCP, TCP_NODELAY,
                           reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
        const Expected<void> prepared = set_nonblocking(accepted);
        if (!prepared.has_value()) {
            buffer->socket.reset();
            state->accept_error = true;
            dispatch_error(state);
            return;
        }
        state->accept_queue.push_back(FdGuard(buffer->socket.release()));
        if (has_event(state->events, EventMask::READABLE)) {
            dispatch_read(state);
        }
    }

    void dispatch_error(const std::shared_ptr<SocketState>& state) {
        if (!state || !state->registered || state->handler == nullptr) {
            return;
        }
        EventHandler* handler = state->handler;
        state->in_callback = true;
        handler->handle_error();
        const std::shared_ptr<SocketState> current = find_state(state->fd);
        if (current && current.get() == state.get()) {
            current->in_callback = false;
            (void)remove(state->fd);
        }
    }

    Expected<void> schedule_timer(EventHandler* handler) {
        const auto iterator = timers_.find(handler);
        if (iterator == timers_.end() || loop_ == nullptr || !loop_->is_open()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        const TimerId id =
            loop_->schedule_after(std::chrono::milliseconds(iterator->second.interval_ms),
                                  [this, handler] { on_timer(handler); });
        if (id == INVALID_TIMER_ID) {
            timers_.erase(iterator);
            return ErrorCode::SOCKET_IO_ERROR;
        }
        const auto current = timers_.find(handler);
        if (current != timers_.end()) {
            current->second.timer_id = id;
        }
        return make_ok();
    }

    void on_timer(EventHandler* handler) {
        const auto iterator = timers_.find(handler);
        if (iterator == timers_.end() || iterator->second.handler == nullptr) {
            return;
        }
        iterator->second.timer_id = INVALID_TIMER_ID;
        EventHandler* target = iterator->second.handler;
        const bool keep = target->handle_read();
        const auto current = timers_.find(handler);
        if (current == timers_.end()) {
            return;
        }
        if (!keep) {
            timers_.erase(current);
            return;
        }
        (void)schedule_timer(handler);
    }

    IocpEventLoop* loop_ = nullptr;
    IocpCompletionDriver completion_;
    std::unordered_map<NativeSocket, std::shared_ptr<SocketState>> sockets_;
    // Descriptors this driver has associated with its completion port. Entries stay
    // after remove() because the socket may still be open and handed to another handler;
    // a descriptor reused by a new socket is attached again successfully and overwrites it.
    std::unordered_set<NativeSocket> attached_sockets_;
    std::unordered_map<EventHandler*, TimerState> timers_;
};

}  // namespace tinyrpc::net::internal

#endif  // TINYRPC_IO_IOCP

#endif  // TINYRPC_NET_IOCP_IO_DRIVER_HPP