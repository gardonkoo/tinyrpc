#ifndef TINYRPC_NET_INTERNAL_TRANSPORT_STATUS_HPP
#define TINYRPC_NET_INTERNAL_TRANSPORT_STATUS_HPP

#include <optional>

#include "tinyrpc/net/io_status.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/transport.hpp"

namespace tinyrpc::net::internal {

// What one refused transport call means, in the vocabulary the state machines speak.
//
// A plain socket answers through the platform error alone, so `socket_error` decides. A
// transport that owns the answer -- a record layer still finishing its handshake, a record
// still owed to a full socket -- reports it through `last_status()`, and that verdict wins:
// the call never reached the socket, so on a completion backend errno carries nothing and on
// a readiness backend it carries an error about a different layer.
inline IoStatus io_status_after(const Transport& transport, int socket_error) noexcept {
    if (const std::optional<IoStatus> owned = transport.last_status()) {
        return *owned;
    }
    if (socket_error_interrupted(socket_error)) {
        return IoStatus::INTERRUPTED;
    }
    if (socket_error_would_block(socket_error)) {
        return IoStatus::WOULD_BLOCK;
    }
    if (socket_error_reset(socket_error)) {
        return IoStatus::PEER_CLOSED;
    }
    return IoStatus::FAILED;
}

}  // namespace tinyrpc::net::internal

#endif  // TINYRPC_NET_INTERNAL_TRANSPORT_STATUS_HPP
