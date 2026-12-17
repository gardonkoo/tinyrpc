#ifndef TINYRPC_NET_IO_BACKEND_HPP
#define TINYRPC_NET_IO_BACKEND_HPP

#include <cstdint>

#if (defined(_WIN32) || defined(__CYGWIN__)) && (!defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0601)
// CancelIoEx and the IOCP socket extensions need Windows 7 or newer. MinGW
// headers default to 0x0502 unless the build overrides it; Cygwin's w32api
// headers need the same floor before they expose the overlapped socket APIs.
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif

// Build-time I/O backend selection.
//
// CMake maps TINYRPC_IO_BACKEND to one of the macros below. A consumer that
// includes the headers without going through CMake gets the same defaults from
// the host platform: Linux uses epoll, Apple and BSD families use kqueue, native
// Windows uses IOCP, and every other POSIX system falls back to poll().
#if defined(TINYRPC_IO_POSIX) && defined(TINYRPC_IO_IOCP)
#error "TINYRPC_IO_POSIX and TINYRPC_IO_IOCP are mutually exclusive"
#endif

#if !defined(TINYRPC_IO_POSIX) && !defined(TINYRPC_IO_IOCP)
#if defined(_WIN32) && !defined(__CYGWIN__)
#define TINYRPC_IO_IOCP 1
#else
#define TINYRPC_IO_POSIX 1
#endif
#endif

#if defined(TINYRPC_IO_IOCP) && (defined(TINYRPC_REACTOR_EPOLL) || \
                                 defined(TINYRPC_REACTOR_KQUEUE) || defined(TINYRPC_REACTOR_POLL))
#error "TINYRPC_IO_IOCP cannot be combined with a readiness reactor selection"
#endif

#if defined(TINYRPC_IO_POSIX)
#if defined(TINYRPC_REACTOR_EPOLL) && \
    (defined(TINYRPC_REACTOR_KQUEUE) || defined(TINYRPC_REACTOR_POLL))
#error "TINYRPC_REACTOR_EPOLL cannot be combined with another reactor selection"
#endif
#if defined(TINYRPC_REACTOR_KQUEUE) && defined(TINYRPC_REACTOR_POLL)
#error "TINYRPC_REACTOR_KQUEUE cannot be combined with TINYRPC_REACTOR_POLL"
#endif
#if !defined(TINYRPC_REACTOR_EPOLL) && !defined(TINYRPC_REACTOR_KQUEUE) && \
    !defined(TINYRPC_REACTOR_POLL)
#if defined(__linux__)
#define TINYRPC_REACTOR_EPOLL 1
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__) || \
    defined(__DragonFly__)
#define TINYRPC_REACTOR_KQUEUE 1
#else
#define TINYRPC_REACTOR_POLL 1
#endif
#endif
#endif

namespace tinyrpc::net::internal {

enum class IoBackend : std::uint8_t {
    Epoll,
    Kqueue,
    Poll,
    Iocp,
};

constexpr IoBackend default_io_backend() noexcept {
#if defined(TINYRPC_IO_IOCP)
    return IoBackend::Iocp;
#elif defined(TINYRPC_REACTOR_EPOLL)
    return IoBackend::Epoll;
#elif defined(TINYRPC_REACTOR_KQUEUE)
    return IoBackend::Kqueue;
#else
    return IoBackend::Poll;
#endif
}

constexpr const char* io_backend_name(IoBackend backend) noexcept {
    switch (backend) {
        case IoBackend::Epoll:
            return "epoll";
        case IoBackend::Kqueue:
            return "kqueue";
        case IoBackend::Poll:
            return "poll";
        case IoBackend::Iocp:
            return "iocp";
    }
    return "unknown";
}

}  // namespace tinyrpc::net::internal

#endif  // TINYRPC_NET_IO_BACKEND_HPP