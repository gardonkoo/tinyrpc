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
// Two independent choices are made at configure time and both end up as macros:
//
//   * the socket ABI, TINYRPC_IO_POSIX (file descriptors) or TINYRPC_IO_WINSOCK
//     (Winsock SOCKET handles);
//   * the event model, either a readiness reactor or the IOCP completion model.
//
// The two are orthogonal. IOCP is a completion model over the Winsock ABI; a
// Winsock readiness poller is the same ABI with a different event model; epoll,
// kqueue and poll are readiness models over the POSIX ABI. Keeping them separate
// is what lets one platform build more than one backends without a second copy of
// the socket layer.
//
// A build exposes exactly one ABI. The two differ in handle type, error codes,
// scatter/gather call shape and buffer lifetime rules, so a translation unit that
// mixed them would have to branch on every socket call; the split stays a build
// decision on purpose.
//
// CMake maps TINYRPC_IO_BACKEND to these macros. A consumer that includes the
// headers without going through CMake gets the same defaults from the host
// platform: Linux uses epoll, Apple and BSD families use kqueue, native Windows
// uses IOCP, and every other POSIX system falls back to poll().
#if defined(TINYRPC_IO_POSIX) && defined(TINYRPC_IO_WINSOCK)
#error \
    "TINYRPC_IO_POSIX and TINYRPC_IO_WINSOCK are mutually exclusive: one build exposes one socket ABI"
#endif

// TINYRPC_IO_IOCP predates the ABI split and still selects the completion event
// model. Every build that sets it speaks Winsock, so the ABI macro follows it here
// rather than asking consumers to define both.
#if defined(TINYRPC_IO_IOCP) && !defined(TINYRPC_IO_WINSOCK)
#define TINYRPC_IO_WINSOCK 1
#endif

#if !defined(TINYRPC_IO_POSIX) && !defined(TINYRPC_IO_WINSOCK)
#if defined(_WIN32) && !defined(__CYGWIN__)
// Native Windows speaks Winsock either way; IOCP is only the default model, so an
// explicitly selected Winsock readiness model keeps the ABI and skips the default.
#if !defined(TINYRPC_REACTOR_WINPOLL)
#define TINYRPC_IO_IOCP 1
#endif
#define TINYRPC_IO_WINSOCK 1
#else
#define TINYRPC_IO_POSIX 1
#endif
#endif

#if defined(TINYRPC_IO_IOCP) && (defined(TINYRPC_REACTOR_EPOLL) || \
                                 defined(TINYRPC_REACTOR_KQUEUE) || defined(TINYRPC_REACTOR_POLL))
#error "TINYRPC_IO_IOCP cannot be combined with a readiness reactor selection"
#endif

// The ABI has to match the event model: nothing drives Winsock handles except the
// Winsock backends, and the POSIX reactors only understand file descriptors.
#if defined(TINYRPC_IO_WINSOCK) && !defined(TINYRPC_IO_IOCP) && !defined(TINYRPC_REACTOR_WINPOLL)
#error \
    "TINYRPC_IO_WINSOCK requires a Winsock event model (TINYRPC_IO_IOCP or TINYRPC_REACTOR_WINPOLL)"
#endif

#if defined(TINYRPC_IO_POSIX) && defined(TINYRPC_REACTOR_WINPOLL)
#error "TINYRPC_REACTOR_WINPOLL requires the Winsock ABI (TINYRPC_IO_WINSOCK)"
#endif

// The two Winsock event models own the same handles in different ways, so a build
// cannot offer both at once.
#if defined(TINYRPC_IO_IOCP) && defined(TINYRPC_REACTOR_WINPOLL)
#error "TINYRPC_IO_IOCP cannot be combined with TINYRPC_REACTOR_WINPOLL"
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
    WinPoll,
    Iocp,
};

constexpr IoBackend default_io_backend() noexcept {
#if defined(TINYRPC_IO_IOCP)
    return IoBackend::Iocp;
#elif defined(TINYRPC_REACTOR_WINPOLL)
    return IoBackend::WinPoll;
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
        case IoBackend::WinPoll:
            return "winpoll";
        case IoBackend::Iocp:
            return "iocp";
    }
    return "unknown";
}

}  // namespace tinyrpc::net::internal

#endif  // TINYRPC_NET_IO_BACKEND_HPP