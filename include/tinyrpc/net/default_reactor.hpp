#ifndef TINYRPC_NET_DEFAULT_REACTOR_HPP
#define TINYRPC_NET_DEFAULT_REACTOR_HPP

#include "tinyrpc/net/io_backend.hpp"

// Backend selection is shared with the platform-guarded backend headers: Linux
// uses epoll/timerfd, Apple and the BSD families use kqueue, and every other
// POSIX system falls back to poll().
#if defined(TINYRPC_IO_IOCP)
#include "tinyrpc/net/iocp_reactor.hpp"
namespace tinyrpc {
using DefaultReactor = IocpReactor;
}  // namespace tinyrpc
#elif defined(TINYRPC_REACTOR_KQUEUE)
#include "tinyrpc/net/kqueue_reactor.hpp"
namespace tinyrpc {
using DefaultReactor = KqueueReactor;
}  // namespace tinyrpc
#elif defined(TINYRPC_REACTOR_EPOLL)
#include "tinyrpc/net/epoll_reactor.hpp"
namespace tinyrpc {
using DefaultReactor = EpollReactor;
}  // namespace tinyrpc
#else
#include "tinyrpc/net/poll_reactor.hpp"
namespace tinyrpc {
using DefaultReactor = PollReactor;
}  // namespace tinyrpc
#endif

#endif  // TINYRPC_NET_DEFAULT_REACTOR_HPP