#ifndef TINYRPC_NET_TRANSPORT_HPP
#define TINYRPC_NET_TRANSPORT_HPP

#include <sys/socket.h>
#include <sys/types.h>

#include <cstddef>
#include <utility>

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

    // Bytes this transport still owes the socket while the caller's write backlog
    // is empty — a partially written record, for instance. Plain TCP always
    // returns 0, because a short send leaves the rest in the caller's backlog.
    virtual std::size_t pending_output() const noexcept { return 0; }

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
        return ::send(socket_.get(), source.data(), source.size(), MSG_NOSIGNAL);
    }

private:
    FdGuard socket_;
};

}  // namespace tinyrpc

#endif  // TINYRPC_NET_TRANSPORT_HPP
