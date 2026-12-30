#ifndef TINYRPC_NET_IOCP_DRIVER_HPP
#define TINYRPC_NET_IOCP_DRIVER_HPP

#include "tinyrpc/net/internal/io_backend.hpp"

#if defined(TINYRPC_IO_IOCP)
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include "tinyrpc/net/internal/winsock_headers.hpp"

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/internal/iocp_completion.hpp"
#include "tinyrpc/net/internal/iocp_event_loop.hpp"
#include "tinyrpc/net/internal/socket_error.hpp"
#include "tinyrpc/net/socket_handle.hpp"

namespace tinyrpc::net::internal {

// Windows reports an overlapped operation's status in the Win32 numbering (1225 =
// ERROR_CONNECTION_REFUSED), while the socket layer and every caller of this seam speak the
// Winsock one (10061 = WSAECONNREFUSED). A completion's code is translated here so a refused
// connect is recognisable downstream instead of arriving as an anonymous failure.
inline int winsock_error_from_completion(int code) noexcept {
    if (code >= 10000 && code <= 11999) {
        return code;
    }
    switch (code) {
        case ERROR_CONNECTION_REFUSED:
            return WSAECONNREFUSED;
        case ERROR_HOST_UNREACHABLE:
            return WSAEHOSTUNREACH;
        case ERROR_NETWORK_UNREACHABLE:
            return WSAENETUNREACH;
        case ERROR_TIMEOUT:
            return WSAETIMEDOUT;
        case ERROR_NETNAME_DELETED:
            return WSAECONNRESET;
        case ERROR_CONNECTION_ABORTED:
            return WSAECONNABORTED;
        case ERROR_OPERATION_ABORTED:
            return WSA_OPERATION_ABORTED;
        default:
            return code;
    }
}

enum class IoOperation : std::uint8_t {
    Read,
    Write,
    Accept,
    Connect,
};

// Completion state for one overlapped socket operation. The state is
// reference-counted between the caller's IoRequest and the driver's active
// table, so a pending OVERLAPPED can never be freed while the kernel or the
// completion port still owns it. Callers keep an IoRequest for the result and
// optional callback; moving or dropping the IoRequest is safe while pending.
class IoRequest {
public:
    using Callback = std::function<void(std::uint32_t bytes_transferred, ErrorCode error)>;

    IoRequest() : state_(std::make_shared<State>()) {}

    explicit IoRequest(Callback callback) : state_(std::make_shared<State>()) {
        state_->callback = std::move(callback);
    }

    ~IoRequest() = default;

    IoRequest(const IoRequest&) = delete;
    IoRequest& operator=(const IoRequest&) = delete;
    IoRequest(IoRequest&&) noexcept = default;
    IoRequest& operator=(IoRequest&&) noexcept = default;

    void set_callback(Callback callback) {
        if (state_) {
            state_->callback = std::move(callback);
        }
    }

    IoOperation operation() const noexcept {
        return state_ ? state_->operation : IoOperation::Read;
    }
    bool pending() const noexcept { return state_ && state_->pending; }
    bool completed() const noexcept { return state_ && state_->completed; }
    std::uint32_t bytes_transferred() const noexcept {
        return state_ ? state_->bytes_transferred : 0;
    }
    ErrorCode error() const noexcept { return state_ ? state_->error : ErrorCode::OK; }
    // The platform's own code behind a failed operation (a WSA code), 0 when the kernel reported
    // none. A connect that the completion backend had to classify keeps its number this way: the
    // mapped ErrorCode is too coarse to tell a refused port from an unreachable host, and
    // IoResult::error is where the seam's callers look for it.
    int platform_error() const noexcept { return state_ ? state_->platform_error : 0; }

private:
    friend class IocpCompletionDriver;

    struct State {
        OVERLAPPED overlapped{};
        Callback callback;
        IoOperation operation = IoOperation::Read;
        NativeSocket socket = INVALID_NATIVE_SOCKET;
        std::uint32_t bytes_transferred = 0;
        ErrorCode error = ErrorCode::OK;
        int platform_error = 0;
        bool pending = false;
        bool completed = false;
        bool canceled = false;
    };

    std::shared_ptr<State> state_;
};

// Associates sockets with an IocpEventLoop completion port and translates
// overlapped Winsock operations into IoRequest completions. Completion
// callbacks run on the loop thread; socket association and start_* are safe to
// call from other threads.
class IocpCompletionDriver final : public IocpCompletionSink {
public:
    explicit IocpCompletionDriver(IocpEventLoop& loop) noexcept : loop_(&loop) {
        loop_->set_completion_sink(this);
    }

    ~IocpCompletionDriver() override;

    IocpCompletionDriver(const IocpCompletionDriver&) = delete;
    IocpCompletionDriver& operator=(const IocpCompletionDriver&) = delete;

    Expected<void> attach(const SocketHandle& socket, std::uintptr_t completion_key = 1);
    Expected<void> attach(NativeSocket socket, std::uintptr_t completion_key = 1);

    Expected<void> start_read(const SocketHandle& socket, void* buffer, std::size_t length,
                              IoRequest& request);
    Expected<void> start_read(NativeSocket socket, void* buffer, std::size_t length,
                              IoRequest& request);
    Expected<void> start_write(const SocketHandle& socket, const void* buffer, std::size_t length,
                               IoRequest& request);
    Expected<void> start_write(NativeSocket socket, const void* buffer, std::size_t length,
                               IoRequest& request);
    Expected<void> start_accept(const SocketHandle& listener, const SocketHandle& accepted,
                                void* buffer, std::size_t length, IoRequest& request);
    Expected<void> start_accept(NativeSocket listener, NativeSocket accepted, void* buffer,
                                std::size_t length, IoRequest& request);
    // ConnectEx requires the socket to be bound first; the caller owns that
    // policy and keeps the socket alive until the completion arrives.
    Expected<void> start_connect(const SocketHandle& socket, const sockaddr* address,
                                 int address_length, IoRequest& request);
    Expected<void> start_connect(NativeSocket socket, const sockaddr* address, int address_length,
                                 IoRequest& request);

    // Requests cancellation without releasing the request state: the kernel
    // completion, when it arrives, is dropped instead of invoking the callback.
    void cancel(IoRequest& request) noexcept;

private:
    void on_iocp_completion(const IocpCompletionPacket& packet) override;

    template <typename Function>
    Expected<Function> load_extension(NativeSocket socket, const GUID& id) {
        Function function = nullptr;
        DWORD bytes = 0;
        const int result =
            ::WSAIoctl(socket, SIO_GET_EXTENSION_FUNCTION_POINTER, const_cast<GUID*>(&id),
                       sizeof(id), &function, sizeof(function), &bytes, nullptr, nullptr);
        if (result == NATIVE_SOCKET_ERROR) {
            return map_socket_error(::WSAGetLastError());
        }
        if (function == nullptr) {
            return ErrorCode::NOT_SUPPORTED;
        }
        return function;
    }

    Expected<void> begin(IoRequest& request, NativeSocket socket, IoOperation operation);
    void rollback(IoRequest& request) noexcept;

    IocpEventLoop* loop_ = nullptr;
    std::mutex mutex_;
    std::unordered_map<OVERLAPPED*, std::shared_ptr<IoRequest::State>> active_;
};

inline IocpCompletionDriver::~IocpCompletionDriver() {
    if (loop_ != nullptr) {
        loop_->clear_completion_sink(this);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& entry : active_) {
        std::shared_ptr<IoRequest::State> state = entry.second;
        if (state && state->pending && is_valid_native_socket(state->socket)) {
            (void)::CancelIoEx(reinterpret_cast<HANDLE>(state->socket), &state->overlapped);
        }
        if (state) {
            state->pending = false;
        }
    }
    active_.clear();
}

inline Expected<void> IocpCompletionDriver::attach(const SocketHandle& socket,
                                                   std::uintptr_t completion_key) {
    return attach(socket.get(), completion_key);
}

inline Expected<void> IocpCompletionDriver::attach(NativeSocket socket,
                                                   std::uintptr_t completion_key) {
    if (loop_ == nullptr || loop_->native_handle() == nullptr || !is_valid_native_socket(socket)) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    const HANDLE result =
        ::CreateIoCompletionPort(reinterpret_cast<HANDLE>(socket), loop_->native_handle(),
                                 static_cast<ULONG_PTR>(completion_key), 0);
    if (result == nullptr) {
        // ERROR_INVALID_PARAMETER means the socket is already associated with a
        // completion port; CreateIoCompletionPort never moves an existing association.
        if (::GetLastError() == ERROR_INVALID_PARAMETER) {
            return ErrorCode::ALREADY_EXISTS;
        }
        return ErrorCode::SOCKET_IO_ERROR;
    }
    return make_ok();
}

inline Expected<void> IocpCompletionDriver::begin(IoRequest& request, NativeSocket socket,
                                                  IoOperation operation) {
    if (loop_ == nullptr || loop_->native_handle() == nullptr || !is_valid_native_socket(socket) ||
        !request.state_) {
        return ErrorCode::INVALID_ARGUMENT;
    }

    const std::shared_ptr<IoRequest::State> state = request.state_;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state->pending) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        state->overlapped = OVERLAPPED{};
        state->operation = operation;
        state->socket = socket;
        state->bytes_transferred = 0;
        state->error = ErrorCode::OK;
        state->platform_error = 0;
        state->pending = true;
        state->completed = false;
        state->canceled = false;
        const auto inserted = active_.emplace(&state->overlapped, state);
        if (!inserted.second) {
            state->pending = false;
            return ErrorCode::ALREADY_EXISTS;
        }
    }
    return make_ok();
}

inline void IocpCompletionDriver::rollback(IoRequest& request) noexcept {
    const std::shared_ptr<IoRequest::State> state = request.state_;
    if (!state) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        active_.erase(&state->overlapped);
    }
    state->pending = false;
    state->socket = INVALID_NATIVE_SOCKET;
}

inline Expected<void> IocpCompletionDriver::start_read(const SocketHandle& socket, void* buffer,
                                                       std::size_t length, IoRequest& request) {
    return start_read(socket.get(), buffer, length, request);
}

inline Expected<void> IocpCompletionDriver::start_read(NativeSocket socket, void* buffer,
                                                       std::size_t length, IoRequest& request) {
    if (!is_valid_native_socket(socket) || buffer == nullptr || length == 0 ||
        length > static_cast<std::size_t>(std::numeric_limits<ULONG>::max())) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    const Expected<void> begun = begin(request, socket, IoOperation::Read);
    if (!begun) {
        return begun;
    }

    WSABUF data{};
    data.buf = static_cast<CHAR*>(buffer);
    data.len = static_cast<ULONG>(length);
    DWORD flags = 0;
    DWORD transferred = 0;
    const int result =
        ::WSARecv(socket, &data, 1, &transferred, &flags, &request.state_->overlapped, nullptr);
    if (result == NATIVE_SOCKET_ERROR) {
        const int error = ::WSAGetLastError();
        if (error != WSA_IO_PENDING) {
            rollback(request);
            return map_socket_error(error);
        }
    }
    return make_ok();
}

inline Expected<void> IocpCompletionDriver::start_write(const SocketHandle& socket,
                                                        const void* buffer, std::size_t length,
                                                        IoRequest& request) {
    return start_write(socket.get(), buffer, length, request);
}

inline Expected<void> IocpCompletionDriver::start_write(NativeSocket socket, const void* buffer,
                                                        std::size_t length, IoRequest& request) {
    if (!is_valid_native_socket(socket) || buffer == nullptr || length == 0 ||
        length > static_cast<std::size_t>(std::numeric_limits<ULONG>::max())) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    const Expected<void> begun = begin(request, socket, IoOperation::Write);
    if (!begun) {
        return begun;
    }

    WSABUF data{};
    data.buf = const_cast<CHAR*>(static_cast<const CHAR*>(buffer));
    data.len = static_cast<ULONG>(length);
    DWORD transferred = 0;
    const int result =
        ::WSASend(socket, &data, 1, &transferred, 0, &request.state_->overlapped, nullptr);
    if (result == NATIVE_SOCKET_ERROR) {
        const int error = ::WSAGetLastError();
        if (error != WSA_IO_PENDING) {
            rollback(request);
            return map_socket_error(error);
        }
    }
    return make_ok();
}

inline Expected<void> IocpCompletionDriver::start_accept(const SocketHandle& listener,
                                                         const SocketHandle& accepted, void* buffer,
                                                         std::size_t length, IoRequest& request) {
    return start_accept(listener.get(), accepted.get(), buffer, length, request);
}

inline Expected<void> IocpCompletionDriver::start_accept(NativeSocket listener,
                                                         NativeSocket accepted, void* buffer,
                                                         std::size_t length, IoRequest& request) {
    const std::size_t address_length = sizeof(sockaddr_storage) + IOCP_ACCEPT_ADDRESS_PADDING;
    if (!is_valid_native_socket(listener) || !is_valid_native_socket(accepted) ||
        buffer == nullptr || length < address_length * 2) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    const Expected<void> begun = begin(request, listener, IoOperation::Accept);
    if (!begun) {
        return begun;
    }

    const GUID accept_id = WSAID_ACCEPTEX;
    const Expected<LPFN_ACCEPTEX> accept_ex = load_extension<LPFN_ACCEPTEX>(listener, accept_id);
    if (!accept_ex) {
        rollback(request);
        return accept_ex.error();
    }

    DWORD transferred = 0;
    const BOOL ok = accept_ex.value()(
        listener, accepted, buffer, 0, static_cast<DWORD>(address_length),
        static_cast<DWORD>(address_length), &transferred, &request.state_->overlapped);
    if (ok == FALSE) {
        const int error = ::WSAGetLastError();
        if (error != WSA_IO_PENDING) {
            rollback(request);
            return map_socket_error(error);
        }
    }
    return make_ok();
}

inline Expected<void> IocpCompletionDriver::start_connect(const SocketHandle& socket,
                                                          const sockaddr* address,
                                                          int address_length, IoRequest& request) {
    return start_connect(socket.get(), address, address_length, request);
}

inline Expected<void> IocpCompletionDriver::start_connect(NativeSocket socket,
                                                          const sockaddr* address,
                                                          int address_length, IoRequest& request) {
    if (!is_valid_native_socket(socket) || address == nullptr || address_length <= 0) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    const Expected<void> begun = begin(request, socket, IoOperation::Connect);
    if (!begun) {
        return begun;
    }

    const GUID connect_id = WSAID_CONNECTEX;
    const Expected<LPFN_CONNECTEX> connect_ex = load_extension<LPFN_CONNECTEX>(socket, connect_id);
    if (!connect_ex) {
        rollback(request);
        return connect_ex.error();
    }

    DWORD transferred = 0;
    const BOOL ok = connect_ex.value()(socket, address, address_length, nullptr, 0, &transferred,
                                       &request.state_->overlapped);
    if (ok == FALSE) {
        const int error = ::WSAGetLastError();
        if (error != WSA_IO_PENDING) {
            // A refusal on loopback can come back here, synchronously, instead of through the
            // completion port. Its number is what separates a refused port from an unreachable
            // one, so it travels with the request even though nothing went pending.
            if (request.state_) {
                request.state_->platform_error = error;
            }
            rollback(request);
            return map_socket_error(error);
        }
    }
    return make_ok();
}

inline void IocpCompletionDriver::cancel(IoRequest& request) noexcept {
    const std::shared_ptr<IoRequest::State> state = request.state_;
    if (!state || !state->pending) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = active_.find(&state->overlapped);
        if (it == active_.end()) {
            return;
        }
        state->canceled = true;
    }
    if (is_valid_native_socket(state->socket)) {
        (void)::CancelIoEx(reinterpret_cast<HANDLE>(state->socket), &state->overlapped);
    }
}

inline void IocpCompletionDriver::on_iocp_completion(const IocpCompletionPacket& packet) {
    if (packet.overlapped == nullptr) {
        return;
    }

    std::shared_ptr<IoRequest::State> state;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = active_.find(packet.overlapped);
        if (it == active_.end()) {
            return;
        }
        state = it->second;
        active_.erase(it);
    }
    if (!state) {
        return;
    }

    state->pending = false;
    state->completed = true;
    state->socket = INVALID_NATIVE_SOCKET;
    state->bytes_transferred = packet.bytes_transferred;
    {
        // A completion carries its status in the Win32 numbering (1225 = ERROR_CONNECTION_REFUSED),
        // while every caller compares against the Winsock one (10061 = WSAECONNREFUSED). Translate
        // before mapping, or a refused connect arrives as an anonymous failure.
        const int code = winsock_error_from_completion(packet.error);
        state->error = code == 0 ? ErrorCode::OK : map_socket_error(code);
        state->platform_error = code;
    }
    IoRequest::Callback callback;
    if (!state->canceled) {
        callback = std::move(state->callback);
    }
    state->canceled = false;
    state->callback = {};
    if (callback) {
        callback(state->bytes_transferred, state->error);
    }
}

}  // namespace tinyrpc::net::internal

#endif  // TINYRPC_IO_IOCP

#endif  // TINYRPC_NET_IOCP_DRIVER_HPP