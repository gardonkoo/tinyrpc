#ifndef TINYRPC_NET_WINSOCK_HPP
#define TINYRPC_NET_WINSOCK_HPP

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/internal/io_backend.hpp"

#if defined(TINYRPC_IO_WINSOCK)
#include <mutex>
#include "tinyrpc/net/internal/winsock_headers.hpp"
#endif

namespace tinyrpc::net::internal {

#if defined(TINYRPC_IO_WINSOCK)
// Owns one WSAStartup/WSACleanup pair. Winsock owns process-wide state, so this
// guard is intentionally small and may be instantiated by tests or embedders
// that want deterministic cleanup on shutdown.
class WinsockScope {
public:
    WinsockScope() noexcept = default;

    ~WinsockScope() { reset(); }

    WinsockScope(const WinsockScope&) = delete;
    WinsockScope& operator=(const WinsockScope&) = delete;

    Expected<void> open() {
        if (started_) {
            return make_ok();
        }
        WSADATA data{};
        if (::WSAStartup(MAKEWORD(2, 2), &data) != 0) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        started_ = true;
        return make_ok();
    }

    void reset() noexcept {
        if (started_) {
            (void)::WSACleanup();
            started_ = false;
        }
    }

    bool started() const noexcept { return started_; }

private:
    bool started_ = false;
};

// Ensures Winsock is initialized once per process. The call is thread-safe and
// idempotent; process exit releases the registration.
inline Expected<void> ensure_winsock() {
    static std::once_flag once;
    static int startup_result = 0;
    std::call_once(once, [] {
        WSADATA data{};
        startup_result = ::WSAStartup(MAKEWORD(2, 2), &data);
    });
    if (startup_result != 0) {
        return ErrorCode::SOCKET_IO_ERROR;
    }
    return make_ok();
}
#else
class WinsockScope {
public:
    Expected<void> open() { return make_ok(); }
    void reset() noexcept {}
    bool started() const noexcept { return false; }
};

inline Expected<void> ensure_winsock() {
    return make_ok();
}
#endif

}  // namespace tinyrpc::net::internal

#endif  // TINYRPC_NET_WINSOCK_HPP