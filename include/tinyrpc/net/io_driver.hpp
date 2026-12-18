#ifndef TINYRPC_NET_IO_DRIVER_HPP
#define TINYRPC_NET_IO_DRIVER_HPP

#include <stdint.h>

#include <cstddef>
#include <cstdint>
#include <functional>

#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/reactor.hpp"
#include "tinyrpc/net/socket_handle.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc {

class FdGuard;
class Transport;

// Platform-neutral result of one non-blocking stream operation.
//
// The state machines above the socket layer only need to tell four outcomes
// apart: bytes moved, nothing available right now, a retryable interruption, and
// a broken or closed stream. Keeping that vocabulary in one enum means a
// completion backend can translate WSA errors here without every server
// learning which error constants the platform uses.
enum class IoStatus : std::uint8_t {
    OK = 0,
    WOULD_BLOCK,
    INTERRUPTED,
    PEER_CLOSED,
    FAILED,
};

struct IoResult {
    std::ptrdiff_t bytes = 0;
    IoStatus status = IoStatus::FAILED;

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