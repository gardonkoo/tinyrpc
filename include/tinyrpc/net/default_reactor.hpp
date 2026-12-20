#ifndef TINYRPC_NET_DEFAULT_REACTOR_HPP
#define TINYRPC_NET_DEFAULT_REACTOR_HPP

#include "tinyrpc/net/internal/io_backend.hpp"

// Backend selection is shared with the platform-guarded backend headers: Linux
// uses epoll/timerfd, Apple and the BSD families use kqueue, every other POSIX
// system falls back to poll(), and Windows offers two models over the same Winsock
// ABI: IOCP completions and a WSAPoll readiness reactor.
#if defined(TINYRPC_IO_IOCP)
#include "tinyrpc/net/internal/iocp_reactor.hpp"
namespace tinyrpc {
using DefaultReactor = ::tinyrpc::net::internal::IocpReactor;
}  // namespace tinyrpc
#elif defined(TINYRPC_REACTOR_WINPOLL)
#include "tinyrpc/net/internal/winsock_poll_reactor.hpp"
namespace tinyrpc {
using DefaultReactor = ::tinyrpc::net::internal::WinsockPollReactor;
}  // namespace tinyrpc
#elif defined(TINYRPC_REACTOR_KQUEUE)
#include "tinyrpc/net/internal/kqueue_reactor.hpp"
namespace tinyrpc {
using DefaultReactor = ::tinyrpc::net::internal::KqueueReactor;
}  // namespace tinyrpc
#elif defined(TINYRPC_REACTOR_EPOLL)
#include "tinyrpc/net/internal/epoll_reactor.hpp"
namespace tinyrpc {
using DefaultReactor = ::tinyrpc::net::internal::EpollReactor;
}  // namespace tinyrpc
#else
#include "tinyrpc/net/internal/poll_reactor.hpp"
namespace tinyrpc {
using DefaultReactor = ::tinyrpc::net::internal::PollReactor;
}  // namespace tinyrpc
#endif

#endif  // TINYRPC_NET_DEFAULT_REACTOR_HPP