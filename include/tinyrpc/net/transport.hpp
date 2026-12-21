#ifndef TINYRPC_NET_TRANSPORT_HPP
#define TINYRPC_NET_TRANSPORT_HPP

#include "tinyrpc/net/internal/io_backend.hpp"

#if defined(TINYRPC_IO_WINSOCK)
#include "tinyrpc/net/internal/winsock_headers.hpp"
#else
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#endif

#include <array>
#include <cstddef>
#include <optional>
#include <string_view>
#include <utility>

#include "tinyrpc/net/io_status.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc {

// The byte stream one Connection talks to.
//
// Plain TCP is the only implementation today. The interface exists so that an
// encrypted or compressed stream can be slotted in without touching framing, the
// read buffer, the write backlog or the reactor: a Connection already assumes that
// one write may take only part of the bytes and that a read may return less than
// it asked for, which is exactly what a TLS record layer does.
//
// Contract, chosen so the plain case stays one syscall:
//   * Never blocks and never throws.
//   * read()  > 0 bytes moved, 0 nothing available right now, < 0 fatal.
//   * write() >= 0 bytes accepted, 0 cannot take more right now.
// An implementation that has an internal verdict to report (a TLS record still
// being assembled, for instance) reports 0, not a negative: negative means the
// stream is broken and the connection should close.
class Transport {
public:
    Transport(const Transport&) = delete;
    Transport& operator=(const Transport&) = delete;

    virtual ~Transport() = default;

    // The native handle the reactor watches. A transport that buffers internally
    // still reports the socket underneath: readiness interest is about when to ask,
    // not about who moves the bytes.
    virtual NativeSocket fd() const noexcept = 0;

    // Reads available plaintext into `destination`.
    virtual std::ptrdiff_t read(MutableBufferView destination) = 0;

    // Hands `source` to the stream and reports how many bytes it accepted.
    virtual std::ptrdiff_t write(BufferView source) = 0;

    // Hands several buffers to the stream in the order given, and reports the total it
    // accepted. This is what keeps a reply from being copied into the connection's backlog
    // before it can leave: the prefix and the body go out as one call.
    virtual std::ptrdiff_t write_scatter(const BufferView* parts, std::size_t count) {
        // A stream with no scatter support of its own writes each part separately, in order.
        std::ptrdiff_t total = 0;
        for (std::size_t index = 0; index < count; ++index) {
            const BufferView part = parts[index];
            if (part.empty()) {
                continue;
            }
            const std::ptrdiff_t moved = write(part);
            if (moved < 0) {
                return total == 0 ? moved : total;
            }
            total += moved;
            if (static_cast<std::size_t>(moved) < part.size()) {
                break;
            }
        }
        return total;
    }

    // Bytes this transport still owes the socket while the caller's write backlog
    // is empty — a partially written record, for instance.
    virtual std::size_t pending_output() const noexcept { return 0; }

    // Why the last read() or write() moved no bytes, when the transport itself knows. A
    // record layer answers "waiting for the handshake" or "a record is still owed" -- states
    // the platform error cannot describe, because the call never reached the socket and, on
    // a completion backend, errno never carried this layer's verdict at all. A plain socket
    // returns nothing here and the platform error stays the only channel, exactly as before.
    virtual std::optional<IoStatus> last_status() const noexcept { return std::nullopt; }

    // Whether socket bytes move through a platform I/O hook owned by the driver.
    // A TLS transport returns true on a completion backend so its provider takes
    // ciphertext from the driver's completed reads and feeds the driver's write
    // queue instead of calling Winsock directly.
    virtual bool uses_driver_socket_io() const noexcept { return false; }

    // The application protocol this stream negotiated, or empty when it negotiated none.
    virtual std::string_view negotiated_protocol() const noexcept { return {}; }

    // False while the transport still owes work before plaintext may flow -- a TLS handshake.
    // A plain socket is ready by definition. A caller that is about to assume a protocol waits
    // on this first, because `negotiated_protocol()` is only meaningful once it turns true.
    virtual bool plaintext_ready() const noexcept { return true; }

protected:
    Transport() = default;
};

// Phase one of the extension layer: plain TCP, one syscall per call, no buffering
// of its own. A TLS transport implements this same interface and is handed the
// accepted descriptor by ConnectionManager::Options::transport_factory.
class PlainTransport final : public Transport {
public:
    explicit PlainTransport(FdGuard socket) : socket_(std::move(socket)) {}

    ~PlainTransport() override {
#if defined(TINYRPC_IO_WINSOCK)
        // Closing a Winsock socket with an outstanding overlapped receive can turn
        // the peer's EOF into a reset; send our FIN while the handle is still ours.
        if (socket_.valid()) {
            (void)::shutdown(socket_.get(), SD_SEND);
        }
#endif
    }

    NativeSocket fd() const noexcept override { return socket_.get(); }

    std::ptrdiff_t read(MutableBufferView destination) override {
#if defined(TINYRPC_IO_WINSOCK)
        const int received = ::recv(socket_.get(), reinterpret_cast<char*>(destination.data()),
                                    static_cast<int>(destination.size()), 0);
        return static_cast<std::ptrdiff_t>(received);
#else
        return ::recv(socket_.get(), destination.data(), destination.size(), 0);
#endif
    }

    std::ptrdiff_t write(BufferView source) override {
#if defined(TINYRPC_IO_WINSOCK)
        const int sent = ::send(socket_.get(), reinterpret_cast<const char*>(source.data()),
                                static_cast<int>(source.size()), tinyrpc::SEND_NO_SIGNAL_FLAGS);
        return static_cast<std::ptrdiff_t>(sent);
#else
        return ::send(socket_.get(), source.data(), source.size(), tinyrpc::SEND_NO_SIGNAL_FLAGS);
#endif
    }

    std::ptrdiff_t write_scatter(const BufferView* parts, std::size_t count) override {
#if defined(TINYRPC_IO_WINSOCK)
        // WSASend takes the whole batch with the same short-write contract as sendmsg:
        // a reply's prefix and body leave in one overlapped-capable call.
        std::ptrdiff_t total = 0;
        std::size_t next = 0;
        while (next < count) {
            std::array<WSABUF, MAX_SCATTER_PARTS> buffers{};
            std::size_t used = 0;
            std::size_t batched = 0;
            while (next < count && used < buffers.size()) {
                const BufferView part = parts[next++];
                if (part.empty()) {
                    continue;
                }
                buffers[used].buf = const_cast<char*>(reinterpret_cast<const char*>(part.data()));
                buffers[used].len = static_cast<ULONG>(part.size());
                batched += part.size();
                ++used;
            }
            if (used == 0) {
                break;
            }
            DWORD sent = 0;
            if (::WSASend(socket_.get(), buffers.data(), static_cast<DWORD>(used), &sent, 0,
                          nullptr, nullptr) == SOCKET_ERROR) {
                return total == 0 ? -1 : total;
            }
            total += static_cast<std::ptrdiff_t>(sent);
            if (static_cast<std::size_t>(sent) < batched) {
                break;
            }
        }
        return total;
#else
        // One sendmsg for the whole frame: the prefix and the body leave in a single syscall,
        // and MSG_NOSIGNAL keeps a peer that went away from raising SIGPIPE, exactly as the
        // single buffer path does. The kernel takes at most IOV_MAX buffers per call, so a
        // longer queue is split into batches while a reply is two.
        std::ptrdiff_t total = 0;
        std::size_t next = 0;
        while (next < count) {
            std::array<iovec, MAX_SCATTER_PARTS> iovecs{};
            std::size_t used = 0;
            std::size_t batched = 0;
            while (next < count && used < iovecs.size()) {
                const BufferView part = parts[next++];
                if (part.empty()) {
                    continue;
                }
                // sendmsg only reads through iov_base, but POSIX declares the field mutable.
                // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
                iovecs[used].iov_base = const_cast<std::uint8_t*>(part.data());
                iovecs[used].iov_len = part.size();
                batched += part.size();
                ++used;
            }
            if (used == 0) {
                break;
            }
            msghdr message{};
            message.msg_iov = iovecs.data();
            message.msg_iovlen = used;
            const std::ptrdiff_t sent =
                ::sendmsg(socket_.get(), &message, tinyrpc::SEND_NO_SIGNAL_FLAGS);
            if (sent < 0) {
                return total == 0 ? sent : total;
            }
            total += sent;
            if (static_cast<std::size_t>(sent) < batched) {
                // The socket filled on this batch: what it did not take stays with the caller.
                break;
            }
        }
        return total;
#endif
    }

private:
    // IOV_MAX is 1024 on Linux, but a frame is two buffers and the split exists only so a
    // queue built by a caller with many parts still goes out in order.
    static constexpr std::size_t MAX_SCATTER_PARTS = 64;

    FdGuard socket_;
};

}  // namespace tinyrpc

#endif  // TINYRPC_NET_TRANSPORT_HPP