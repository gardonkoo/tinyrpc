#ifndef TINYRPC_NET_IO_DRIVER_HPP
#define TINYRPC_NET_IO_DRIVER_HPP

#include <cstddef>
#include <cstdint>
#include <functional>

#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/io_status.hpp"
#include "tinyrpc/net/reactor.hpp"
#include "tinyrpc/net/socket_handle.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc {

class FdGuard;
class Transport;
struct SocketAddress;

struct IoResult {
    std::ptrdiff_t bytes = 0;
    IoStatus status = IoStatus::FAILED;
    // The socket error behind a failed connect, in the platform's own numbering (an errno or a
    // WSA code); 0 when the operation never reached a socket call. Nothing else sets it, and a
    // caller that only reads bytes and status behaves exactly as before.
    int error = 0;

    constexpr bool ok() const noexcept { return status == IoStatus::OK; }
    constexpr bool would_block() const noexcept { return status == IoStatus::WOULD_BLOCK; }
    constexpr bool interrupted() const noexcept { return status == IoStatus::INTERRUPTED; }
    constexpr bool peer_closed() const noexcept { return status == IoStatus::PEER_CLOSED; }
    constexpr bool failed() const noexcept { return status == IoStatus::FAILED; }

    static constexpr IoResult success(std::ptrdiff_t count) noexcept {
        return IoResult{count, IoStatus::OK};
    }
    static constexpr IoResult status_only(IoStatus value) noexcept { return IoResult{0, value}; }
};

// The seam between the network state machines and the platform I/O backend.
//
// On POSIX the driver is a readiness reactor (::tinyrpc::net::internal::ReactorIoDriver): it runs
// one non-blocking attempt and reports whether the caller should wait for the socket to become
// ready. On a completion backend the same interface is implemented by starting an overlapped
// operation and resolving to one of these outcomes when the kernel reports it, so Connection and
// the servers stop depending on errno, epoll flags or a concrete reactor type.
class IoDriver {
public:
    IoDriver(const IoDriver&) = delete;
    IoDriver& operator=(const IoDriver&) = delete;

    virtual ~IoDriver() = default;

    virtual IoResult read(Transport& transport, MutableBufferView destination) = 0;

    // Drains bytes the backend has already buffered without starting a new wait. A
    // connection handed from one handler to another uses this so bytes the kernel already
    // delivered are not dropped with the old registration. Readiness backends have no
    // internal read buffer and can reuse the ordinary non-blocking read.
    virtual IoResult read_buffered(Transport& transport, MutableBufferView destination) {
        return read(transport, destination);
    }

    virtual IoResult write(Transport& transport, BufferView source) = 0;

    virtual IoResult write_scatter(Transport& transport, const BufferView* parts,
                                   std::size_t count) = 0;

    // Obtains one pending connection from a listening socket owned by the
    // driver. Readiness backends call accept() directly; a completion backend
    // hands over a socket whose AcceptEx operation has already completed.
    virtual IoResult accept(NativeSocket fd, FdGuard& accepted) {
        (void)fd;
        (void)accepted;
        return IoResult::status_only(IoStatus::FAILED);
    }

    // Issues one non-blocking connect and returns without waiting. An OK result means the
    // handshake finished inside the call; WOULD_BLOCK means it is running and the registered
    // handler will be woken for writability. An address is issued once per descriptor: the
    // wake-up reports what the kernel decided through connect_settled() instead of issuing a
    // second connect. A backend that cannot connect asynchronously answers FAILED rather than
    // pretending, so nothing above this seam mistakes "not implemented" for "refused".
    virtual IoResult connect(NativeSocket fd, const SocketAddress& address) {
        (void)fd;
        (void)address;
        return IoResult::status_only(IoStatus::FAILED);
    }

    // The verdict of a connect() that answered WOULD_BLOCK, once the driver has woken the
    // handler for that descriptor. A readiness backend reads SO_ERROR here; a completion
    // backend reports what the kernel said when the overlapped connect completed. WOULD_BLOCK
    // means the operation is still in flight.
    virtual IoResult connect_settled(NativeSocket fd) {
        (void)fd;
        return IoResult::status_only(IoStatus::FAILED);
    }

    virtual Expected<void> add(NativeSocket fd, EventHandler* handler,
                               EventMask events = EventMask::READABLE | EventMask::EDGE) = 0;

    virtual Expected<void> modify(NativeSocket fd, EventMask events) = 0;

    virtual Expected<void> remove(NativeSocket fd) = 0;

    virtual Expected<void> add_timer(EventHandler* handler, std::uint32_t interval_ms) = 0;

    virtual void remove_timer(EventHandler* handler) = 0;

    virtual void post(std::function<void()> task) = 0;

protected:
    IoDriver() = default;
};

}  // namespace tinyrpc

#endif  // TINYRPC_NET_IO_DRIVER_HPP