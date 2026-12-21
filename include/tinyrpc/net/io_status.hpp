#ifndef TINYRPC_NET_IO_STATUS_HPP
#define TINYRPC_NET_IO_STATUS_HPP

#include <cstdint>

namespace tinyrpc {

// Platform-neutral result of one non-blocking stream operation.
//
// The state machines above the socket layer only need to tell four outcomes apart: bytes
// moved, nothing available right now, a retryable interruption, and a broken or closed
// stream. Keeping that vocabulary in one enum means a completion backend can translate WSA
// errors here without every server learning which error constants the platform uses -- and
// it is also the vocabulary a transport answers in when it, rather than the socket, decided
// the outcome (see `Transport::last_status()`): a record layer still shaking hands never
// reached the socket, so there is no platform error that could describe it.
enum class IoStatus : std::uint8_t {
    OK = 0,
    WOULD_BLOCK,
    INTERRUPTED,
    PEER_CLOSED,
    FAILED,
};

}  // namespace tinyrpc

#endif  // TINYRPC_NET_IO_STATUS_HPP
