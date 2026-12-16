#ifndef TINYRPC_NET_TRANSPORT_HPP
#define TINYRPC_NET_TRANSPORT_HPP

#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>

#include <array>
#include <cstddef>
#include <string_view>
#include <utility>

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

    // The descriptor the reactor watches. A transport that buffers internally
    // still reports the socket underneath: epoll interest is about when to ask,
    // not about who moves the bytes.
    virtual int fd() const noexcept = 0;

    // Reads available plaintext into `destination`.
    virtual std::ptrdiff_t read(MutableBufferView destination) = 0;

    // Hands `source` to the stream and reports how many bytes it accepted.
    virtual std::ptrdiff_t write(BufferView source) = 0;

    // Hands several buffers to the stream in the order given, and reports the total it
    // accepted. This is what keeps a reply from being copied into the connection's backlog
    // before it can leave: the prefix and the body go out as one call.
    //
    // A short return means the last buffer it reached was taken partly or not at all, so
    // the caller keeps exactly the tail that was not accepted. A fatal error after some
    // bytes moved is reported as the accepted count: the caller retries the remainder and
    // the next call surfaces the error.
    virtual std::ptrdiff_t write_scatter(const BufferView* parts, std::size_t count) {
        // A stream with no scatter support of its own writes each part separately, in order.
        // A record layer lands here, and one record per part is legal and keeps the bytes
        // where framing put them.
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
    // is empty — a partially written record, for instance. Plain TCP always
    // returns 0, because a short send leaves the rest in the caller's backlog.
    virtual std::size_t pending_output() const noexcept { return 0; }

    // The application protocol this stream negotiated, or empty when it negotiated none:
    // plain TCP has nothing to negotiate, and a TLS stream whose peer sent no ALPN is
    // unidentified rather than wrong. A listener that serves more than one protocol reads
    // this before it reads the first byte, because after a TLS handshake the first byte no
    // longer says which protocol the peer intends.
    virtual std::string_view negotiated_protocol() const noexcept { return {}; }

protected:
    Transport() = default;
};

// Phase one of the extension layer: plain TCP, one syscall per call, no buffering
// of its own. A TLS transport implements this same interface and is handed the
// accepted descriptor by ConnectionManager::Options::transport_factory.
class PlainTransport final : public Transport {
public:
    explicit PlainTransport(FdGuard socket) : socket_(std::move(socket)) {}

    int fd() const noexcept override { return socket_.get(); }

    std::ptrdiff_t read(MutableBufferView destination) override {
        return ::recv(socket_.get(), destination.data(), destination.size(), 0);
    }

    std::ptrdiff_t write(BufferView source) override {
        return ::send(socket_.get(), source.data(), source.size(), tinyrpc::SEND_NO_SIGNAL_FLAGS);
    }

    std::ptrdiff_t write_scatter(const BufferView* parts, std::size_t count) override {
        // One sendmsg for the whole frame: the prefix and the body leave in a single syscall,
        // and MSG_NOSIGNAL keeps a peer that went away from raising SIGPIPE, exactly as the
        // single buffer path does. The kernel takes at most IOV_MAX buffers per call, so a
        // longer queue is split into batches while a reply is two.
        std::ptrdiff_t total = 0;
        std::size_t next = 0;
        while (next < count) {
            std::array<iovec, kMaxScatterParts> iovecs{};
            std::size_t used = 0;
            std::size_t batched = 0;
            while (next < count && used < iovecs.size()) {
                const BufferView part = parts[next++];
                if (part.empty()) {
                    continue;
                }
                // sendmsg never writes through iov_base, but iovec is declared with a
                // mutable pointer, so the cast is the API's, not ours.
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
    }

private:
    // IOV_MAX is 1024 on Linux, but a frame is two buffers and the split exists only so a
    // queue built by a caller with many parts still goes out in order.
    static constexpr std::size_t kMaxScatterParts = 64;

    FdGuard socket_;
};

}  // namespace tinyrpc

#endif  // TINYRPC_NET_TRANSPORT_HPP
