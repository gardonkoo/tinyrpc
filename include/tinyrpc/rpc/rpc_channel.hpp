#ifndef TINYRPC_RPC_RPC_CHANNEL_HPP
#define TINYRPC_RPC_RPC_CHANNEL_HPP

#include <poll.h>
#include <sys/socket.h>

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc::rpc {

// Synchronous unary client channel over one TCP connection.
//
// Frames are sent one at a time: a call writes its request, then reads until a
// response frame with the matching request id arrives. The socket is
// non-blocking and every wait is bounded by the call deadline, so a dead peer
// turns into CONNECTION_TIMEOUT instead of a hung thread.
class RpcChannel {
public:
    using Clock = std::chrono::steady_clock;

    explicit RpcChannel(std::string host, std::uint16_t port,
                        std::uint32_t timeout_ms = CLIENT_DEFAULT_REQUEST_TIMEOUT_MS)
        : host_(std::move(host)), port_(port), timeout_ms_(timeout_ms) {}

    RpcChannel(const RpcChannel&) = delete;
    RpcChannel& operator=(const RpcChannel&) = delete;

    ~RpcChannel() { close(); }

    Expected<Buffer> call(std::string_view service, std::string_view method, BufferView request,
                          std::uint32_t timeout_ms = 0) {
        if (service.empty() || method.empty()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        const std::uint32_t budget = timeout_ms == 0 ? timeout_ms_ : timeout_ms;
        const auto deadline = Clock::now() + std::chrono::milliseconds(budget);

        const Expected<void> connected = ensure_connected(deadline);
        if (!connected) {
            return connected.error();
        }

        const std::uint64_t request_id = next_request_id_++;
        codec::FrameHeader header;
        header.type = codec::MessageType::UNARY_REQUEST;
        header.request_id = request_id;

        Buffer encoded;
        const Expected<void> framed =
            codec::encode_frame(header, BufferView(service), BufferView(method), request, encoded);
        if (!framed) {
            return framed.error();
        }
        const Expected<void> sent = send_all(encoded.view(), deadline);
        if (!sent) {
            close();
            return sent.error();
        }

        Expected<Buffer> response = receive_response(request_id, deadline);
        if (!response) {
            // A framing or timeout failure leaves the stream unusable.
            if (response.error() == ErrorCode::CONNECTION_TIMEOUT ||
                response.error() == ErrorCode::MALFORMED_FRAME ||
                response.error() == ErrorCode::TRUNCATED ||
                response.error() == ErrorCode::CONNECTION_CLOSED) {
                close();
            }
        }
        return response;
    }

    void close() noexcept {
        socket_.reset();
        incoming_.clear();
    }

    bool connected() const noexcept { return socket_.valid(); }

    const std::string& host() const noexcept { return host_; }

    std::uint16_t port() const noexcept { return port_; }

private:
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

    bool wait_for(short events, Clock::time_point deadline) {
        for (;;) {
            const int timeout = remaining_ms(deadline);
            if (timeout == 0) {
                return false;
            }
            pollfd pending{};
            pending.fd = socket_.get();
            pending.events = events;
            const int ready = ::poll(&pending, 1, timeout);
            if (ready > 0) {
                return true;
            }
            if (ready == 0) {
                return false;
            }
            if (errno != EINTR) {
                return false;
            }
        }
    }

    Expected<void> ensure_connected(Clock::time_point deadline) {
        if (socket_.valid()) {
            return make_ok();
        }
        const int timeout = remaining_ms(deadline);
        if (timeout == 0) {
            return ErrorCode::CONNECTION_TIMEOUT;
        }
        auto connected = connect_tcp(host_, port_, static_cast<std::uint32_t>(timeout));
        if (!connected) {
            TINYRPC_LOG_WARN("cannot connect to %s:%u: %s", host_.c_str(), port_,
                             std::string(tinyrpc::to_string(connected.error())).c_str());
            return connected.error();
        }
        socket_ = std::move(connected.value());
        incoming_.clear();
        TINYRPC_LOG_DEBUG("channel connected to %s:%u", host_.c_str(), port_);
        return make_ok();
    }

    Expected<void> send_all(BufferView data, Clock::time_point deadline) {
        std::size_t offset = 0;
        while (offset < data.size()) {
            const ssize_t sent =
                ::send(socket_.get(), data.data() + offset, data.size() - offset, MSG_NOSIGNAL);
            if (sent > 0) {
                offset += static_cast<std::size_t>(sent);
                continue;
            }
            if (sent < 0 && errno == EINTR) {
                continue;
            }
            if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                if (!wait_for(POLLOUT, deadline)) {
                    return ErrorCode::CONNECTION_TIMEOUT;
                }
                continue;
            }
            return ErrorCode::IO_ERROR;
        }
        return make_ok();
    }

    Expected<Buffer> receive_response(std::uint64_t request_id, Clock::time_point deadline) {
        std::uint8_t chunk[4096];
        for (;;) {
            const auto decoded = codec::decode_frame(incoming_.view());
            if (decoded.has_value()) {
                const codec::Frame& frame = decoded.value();
                if (frame.header.type != codec::MessageType::UNARY_RESPONSE) {
                    return ErrorCode::MALFORMED_FRAME;
                }
                if (frame.header.request_id != request_id) {
                    TINYRPC_LOG_WARN("response request id=%llu does not match %llu",
                                     frame.header.request_id, request_id);
                    return ErrorCode::MALFORMED_FRAME;
                }
                const Expected<void> status = check_status(frame.header.status);
                Buffer payload;
                if (status) {
                    payload.append(frame.payload);
                }
                incoming_.consume(frame.encoded.size());
                if (!status) {
                    return status.error();
                }
                return payload;
            }
            if (decoded.error() != ErrorCode::TRUNCATED) {
                return decoded.error();
            }

            const ssize_t received = ::recv(socket_.get(), chunk, sizeof(chunk), 0);
            if (received > 0) {
                incoming_.append(chunk, static_cast<std::size_t>(received));
                continue;
            }
            if (received == 0) {
                return ErrorCode::CONNECTION_CLOSED;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (!wait_for(POLLIN, deadline)) {
                    return ErrorCode::CONNECTION_TIMEOUT;
                }
                continue;
            }
            return ErrorCode::IO_ERROR;
        }
    }

    std::string host_;
    std::uint16_t port_ = 0;
    std::uint32_t timeout_ms_ = CLIENT_DEFAULT_REQUEST_TIMEOUT_MS;
    FdGuard socket_;
    Buffer incoming_;
    std::uint64_t next_request_id_ = 1;
};

}  // namespace tinyrpc::rpc

#endif  // TINYRPC_RPC_RPC_CHANNEL_HPP
