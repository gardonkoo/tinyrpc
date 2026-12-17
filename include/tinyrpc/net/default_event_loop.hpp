#ifndef TINYRPC_NET_DEFAULT_EVENT_LOOP_HPP
#define TINYRPC_NET_DEFAULT_EVENT_LOOP_HPP

#include <memory>

#include "tinyrpc/net/event_loop.hpp"
#include "tinyrpc/net/io_backend.hpp"

#if defined(TINYRPC_IO_IOCP)
#include "tinyrpc/net/iocp_event_loop.hpp"
#else
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/reactor_event_loop.hpp"
#endif

namespace tinyrpc {

// Builds the EventLoop implementation selected for this platform.
inline std::unique_ptr<EventLoop> make_default_event_loop() {
#if defined(TINYRPC_IO_IOCP)
    return std::make_unique<IocpEventLoop>();
#else
    return std::make_unique<ReactorEventLoop>(std::make_unique<DefaultReactor>());
#endif
}

}  // namespace tinyrpc

#endif  // TINYRPC_NET_DEFAULT_EVENT_LOOP_HPP