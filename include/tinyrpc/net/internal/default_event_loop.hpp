#ifndef TINYRPC_NET_DEFAULT_EVENT_LOOP_HPP
#define TINYRPC_NET_DEFAULT_EVENT_LOOP_HPP

#include <memory>

#include "tinyrpc/net/internal/event_loop.hpp"
#include "tinyrpc/net/internal/io_backend.hpp"

#if defined(TINYRPC_IO_IOCP)
#include "tinyrpc/net/internal/iocp_event_loop.hpp"
#else
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/internal/reactor_event_loop.hpp"
#endif

namespace tinyrpc::net::internal {

// Builds the EventLoop implementation selected for this platform.
//
// IOCP is a completion model and needs its own loop. Every readiness backend,
// including the Winsock one selected by TINYRPC_REACTOR_WINPOLL, is served by
// ReactorEventLoop over DefaultReactor, so the upper layers see one seam.
inline std::unique_ptr<EventLoop> make_default_event_loop() {
#if defined(TINYRPC_IO_IOCP)
    return std::make_unique<IocpEventLoop>();
#else
    return std::make_unique<ReactorEventLoop>(std::make_unique<DefaultReactor>());
#endif
}

}  // namespace tinyrpc::net::internal

#endif  // TINYRPC_NET_DEFAULT_EVENT_LOOP_HPP