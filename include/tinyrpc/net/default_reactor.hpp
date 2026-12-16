#ifndef TINYRPC_NET_DEFAULT_REACTOR_HPP
#define TINYRPC_NET_DEFAULT_REACTOR_HPP

#if defined(__APPLE__)
#include "tinyrpc/net/kqueue_reactor.hpp"
namespace tinyrpc {
using DefaultReactor = KqueueReactor;
}  // namespace tinyrpc
#else
#include "tinyrpc/net/epoll_reactor.hpp"
namespace tinyrpc {
using DefaultReactor = EpollReactor;
}  // namespace tinyrpc
#endif

#endif  // TINYRPC_NET_DEFAULT_REACTOR_HPP