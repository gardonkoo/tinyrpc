#ifndef TINYRPC_IDL_MESSAGE_STREAM_HPP
#define TINYRPC_IDL_MESSAGE_STREAM_HPP

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::idl {

// The bytes-level view of an open stream, as a generated service handler sees it.
//
// Generated server stubs take this interface rather than the RPC server's own stream
// handle for one reason: idlc output must not include the server header. A generated
// handler therefore speaks the four operations every stream has, and whichever side
// implements them -- the server's handler handle, a test double, or a caller-side handle
// -- plugs in without the generated code knowing which.
//
// The semantics are the ones `RpcServer::ServerStream` already has, which is what makes
// the inheritance a no-op there:
//  - recv() answers true with a message, false when the peer ended cleanly, and an error
//    when the stream ended with one;
//  - send() queues one message and is refused once the stream is over in either
//    direction;
//  - finish() ends the stream with OK and is idempotent;
//  - fail() ends it with the status the error maps to, and is what a handler that gave
//    up tells the peer instead of leaving the disconnection to speak for it.
class MessageStream {
public:
    virtual ~MessageStream() = default;

    virtual Expected<bool> recv(Buffer& out) = 0;

    virtual Expected<void> send(BufferView payload) = 0;

    virtual Expected<void> finish() = 0;

    virtual Expected<void> fail(ErrorCode error) = 0;
};

}  // namespace tinyrpc::idl

#endif  // TINYRPC_IDL_MESSAGE_STREAM_HPP
