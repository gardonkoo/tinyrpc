#ifndef TINYRPC_NET_IOCP_REACTOR_HPP
#define TINYRPC_NET_IOCP_REACTOR_HPP

#include "tinyrpc/net/internal/io_backend.hpp"

#if defined(TINYRPC_IO_IOCP)

#include <cstdint>
#include <functional>
#include <utility>

#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/internal/iocp_event_loop.hpp"
#include "tinyrpc/net/internal/iocp_io_driver.hpp"
#include "tinyrpc/net/reactor.hpp"

namespace tinyrpc::net::internal {

// Reactor facade over IocpEventLoop and IocpIoDriver.
//
// RpcServer and the HTTP servers already own a Reactor; keeping that shape
// lets them run on completion I/O without a second lifecycle API. The
// difference from a readiness reactor is visible to IoDriverHolder through
// io_driver(): connections receive the completion driver directly instead of
// wrapping this facade in ReactorIoDriver.
class IocpReactor final : public Reactor {
public:
    IocpReactor() = default;

    ~IocpReactor() override = default;

    IocpReactor(const IocpReactor&) = delete;
    IocpReactor& operator=(const IocpReactor&) = delete;

    Expected<void> open() override { return loop_.open(); }

    bool is_open() const noexcept override { return loop_.is_open(); }

    Expected<void> add(NativeSocket fd, EventHandler* handler,
                       EventMask events = EventMask::READABLE | EventMask::EDGE) override {
        return driver_.add(fd, handler, events);
    }

    Expected<void> modify(NativeSocket fd, EventMask events) override {
        return driver_.modify(fd, events);
    }

    Expected<void> remove(NativeSocket fd) override { return driver_.remove(fd); }

    Expected<void> add_timer(EventHandler* handler, std::uint32_t interval_ms) override {
        return driver_.add_timer(handler, interval_ms);
    }

    void remove_timer(EventHandler* handler) override { driver_.remove_timer(handler); }

    Expected<void> run() override { return loop_.run(); }

    void post(std::function<void()> task) override { driver_.post(std::move(task)); }

    void stop() override { loop_.stop(); }

    bool running() const noexcept override { return loop_.running(); }

    IoDriver* io_driver() noexcept override { return &driver_; }

private:
    IocpEventLoop loop_;
    IocpIoDriver driver_{loop_};
};

}  // namespace tinyrpc::net::internal

#endif  // TINYRPC_IO_IOCP

#endif  // TINYRPC_NET_IOCP_REACTOR_HPP