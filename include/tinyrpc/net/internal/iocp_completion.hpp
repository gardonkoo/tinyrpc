#ifndef TINYRPC_NET_IOCP_COMPLETION_HPP
#define TINYRPC_NET_IOCP_COMPLETION_HPP

#include "tinyrpc/net/internal/io_backend.hpp"

#if defined(TINYRPC_IO_IOCP)
#include <cstdint>
#include "tinyrpc/net/internal/winsock_headers.hpp"

namespace tinyrpc::net::internal {

struct IocpCompletionPacket {
    std::uintptr_t completion_key = 0;
    OVERLAPPED* overlapped = nullptr;
    std::uint32_t bytes_transferred = 0;
    int error = 0;
};

// Receives completions dequeued by IocpEventLoop on the loop thread. The loop
// owns the sink pointer only for dispatch; the sink must outlive its
// registration or clear it before destruction.
class IocpCompletionSink {
public:
    virtual ~IocpCompletionSink() = default;
    virtual void on_iocp_completion(const IocpCompletionPacket& packet) = 0;
};

}  // namespace tinyrpc::net::internal
#endif

#endif  // TINYRPC_NET_IOCP_COMPLETION_HPP