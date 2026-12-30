#ifndef TINYRPC_NET_REACTOR_IO_DRIVER_HPP
#define TINYRPC_NET_REACTOR_IO_DRIVER_HPP

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <utility>

#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/internal/socket_error.hpp"
#include "tinyrpc/net/io_driver.hpp"
#include "tinyrpc/net/reactor.hpp"
#include "tinyrpc/net/transport.hpp"

namespace tinyrpc::net::internal {

// Readiness implementation of IoDriver over a POSIX Reactor.
//
// It owns every errno translation: transport calls still return the C-style
// result their syscall produced, and this adapter turns that into the small
// platform-neutral IoResult vocabulary the network state machines consume. The
// one exception is a transport that answers for itself through last_status():
// its verdict wins, because a state it chose (a handshake still running, a
// record still owed) never reached the socket and no platform error describes it.
class ReactorIoDriver final : public IoDriver {
public:
    explicit ReactorIoDriver(Reactor& reactor) noexcept : reactor_(&reactor) {}

    IoResult read(Transport& transport, MutableBufferView destination) override {
        const std::ptrdiff_t received = transport.read(destination);
        if (received > 0) {
            return IoResult::success(received);
        }
        if (received == 0) {
            return IoResult::status_only(IoStatus::PEER_CLOSED);
        }
        return classify(transport);
    }

    IoResult write(Transport& transport, BufferView source) override {
        const std::ptrdiff_t sent = transport.write(source);
        if (sent >= 0) {
            return IoResult::success(sent);
        }
        return classify(transport);
    }

    IoResult write_scatter(Transport& transport, const BufferView* parts,
                           std::size_t count) override {
        const std::ptrdiff_t sent = transport.write_scatter(parts, count);
        if (sent >= 0) {
            return IoResult::success(sent);
        }
        return classify(transport);
    }

    IoResult accept(NativeSocket listener, FdGuard& accepted) override {
        auto result = accept_connection(listener);
        if (result.has_value()) {
            accepted = std::move(*result);
            return IoResult::success(1);
        }
        const int code = last_socket_error();
        if (socket_error_would_block(code)) {
            return IoResult::status_only(IoStatus::WOULD_BLOCK);
        }
        if (socket_error_interrupted(code)) {
            return IoResult::status_only(IoStatus::INTERRUPTED);
        }
        return IoResult::status_only(IoStatus::FAILED);
    }

    IoResult connect(NativeSocket fd, const SocketAddress& address) override {
        if (address.length == 0) {
            return IoResult::status_only(IoStatus::FAILED);
        }
        if (::connect(fd, address.sockaddr_ptr(), address.length) == 0) {
            return IoResult::success(1);
        }
        const int code = last_socket_error();
#if defined(TINYRPC_IO_WINSOCK)
        constexpr int kAlreadyConnected = WSAEISCONN;
#else
        constexpr int kAlreadyConnected = EISCONN;
#endif
        if (code == kAlreadyConnected) {
            // A caller that lost track of a descriptor which already finished gets the truth
            // instead of a failure it would try the next address over.
            return IoResult::success(1);
        }
        if (socket_error_would_block(code)) {
            return IoResult::status_only(IoStatus::WOULD_BLOCK);
        }
        if (socket_error_interrupted(code)) {
            return IoResult::status_only(IoStatus::INTERRUPTED);
        }
        return IoResult{0, IoStatus::FAILED, code};
    }

    IoResult connect_settled(NativeSocket fd) override {
        // Readiness said "writable"; only SO_ERROR knows whether the handshake succeeded, and
        // reading it also clears it, which is why this is the one place that reads it.
        const Expected<int> pending = socket_option(fd, SOL_SOCKET, SO_ERROR);
        if (!pending.has_value()) {
            return IoResult{0, IoStatus::FAILED, last_socket_error()};
        }
        if (pending.value() == 0) {
            return IoResult::success(1);
        }
        return IoResult{0, IoStatus::FAILED, pending.value()};
    }

    Expected<void> add(NativeSocket fd, EventHandler* handler, EventMask events) override {
        return reactor_->add(fd, handler, events);
    }

    Expected<void> modify(NativeSocket fd, EventMask events) override {
        return reactor_->modify(fd, events);
    }

    Expected<void> remove(NativeSocket fd) override { return reactor_->remove(fd); }

    Expected<void> add_timer(EventHandler* handler, std::uint32_t interval_ms) override {
        return reactor_->add_timer(handler, interval_ms);
    }

    void remove_timer(EventHandler* handler) override { reactor_->remove_timer(handler); }

    void post(std::function<void()> task) override { reactor_->post(std::move(task)); }

    bool is_open() const noexcept { return reactor_ != nullptr && reactor_->is_open(); }

    void stop() noexcept {
        if (reactor_ != nullptr) {
            reactor_->stop();
        }
    }

    bool running() const noexcept { return reactor_ != nullptr && reactor_->running(); }

private:
    // A transport that owns the answer goes first; only a plain socket falls through to the
    // platform error.
    static IoResult classify(const Transport& transport) noexcept {
        if (const std::optional<IoStatus> owned = transport.last_status()) {
            return IoResult::status_only(*owned);
        }
        return classify_errno();
    }

    static IoResult classify_errno() noexcept {
#if defined(TINYRPC_IO_WINSOCK)
        const int code = last_socket_error();
        switch (code) {
            case WSAEINTR:
                return IoResult::status_only(IoStatus::INTERRUPTED);
            case WSAEWOULDBLOCK:
            case WSAEINPROGRESS:
                return IoResult::status_only(IoStatus::WOULD_BLOCK);
            case WSAECONNRESET:
            case WSAECONNABORTED:
            case WSAENOTCONN:
            case WSAESHUTDOWN:
                return IoResult::status_only(IoStatus::PEER_CLOSED);
            default:
                return IoResult::status_only(IoStatus::FAILED);
        }
#else
        const int code = errno;
        if (code == EINTR) {
            return IoResult::status_only(IoStatus::INTERRUPTED);
        }
        if (code == EAGAIN || code == EWOULDBLOCK) {
            return IoResult::status_only(IoStatus::WOULD_BLOCK);
        }
        if (code == ECONNRESET || code == ECONNABORTED || code == EPIPE) {
            return IoResult::status_only(IoStatus::PEER_CLOSED);
        }
        return IoResult::status_only(IoStatus::FAILED);
#endif
    }

    Reactor* reactor_;
};

// Holds either a caller-owned IoDriver or a ReactorIoDriver built around the
// legacy Reactor& constructors. Keeping the adapter in one small member lets
// every server accept both a seam instance and an existing Reactor& without
// changing callers that still construct a reactor directly.
class IoDriverHolder {
public:
    explicit IoDriverHolder(Reactor& reactor) {
        IoDriver* provided = reactor.io_driver();
        if (provided != nullptr) {
            driver_ = provided;
            return;
        }
        owned_ = std::make_unique<ReactorIoDriver>(reactor);
        driver_ = owned_.get();
    }

    explicit IoDriverHolder(IoDriver& driver) noexcept : driver_(&driver) {}

    IoDriverHolder(const IoDriverHolder&) = delete;
    IoDriverHolder& operator=(const IoDriverHolder&) = delete;

    IoDriver& get() const noexcept { return *driver_; }

private:
    std::unique_ptr<ReactorIoDriver> owned_;
    IoDriver* driver_;
};

}  // namespace tinyrpc::net::internal

#endif  // TINYRPC_NET_REACTOR_IO_DRIVER_HPP