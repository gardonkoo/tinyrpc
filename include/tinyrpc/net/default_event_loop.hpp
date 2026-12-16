#ifndef TINYRPC_NET_DEFAULT_EVENT_LOOP_HPP
#define TINYRPC_NET_DEFAULT_EVENT_LOOP_HPP

#include <memory>

#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/event_loop.hpp"
#include "tinyrpc/net/reactor_event_loop.hpp"

namespace tinyrpc {

// Builds the EventLoop implementation selected for this platform.
inline std::unique_ptr<EventLoop> make_default_event_loop() {
    return std::make_unique<ReactorEventLoop>(std::make_unique<DefaultReactor>());
}

}  // namespace tinyrpc

#endif  // TINYRPC_NET_DEFAULT_EVENT_LOOP_HPP