// The sample that shows the two reply shapes of the same echo side by side.
//
// Why this file exists: `docs/rpc_usage.md` says a reply returned by value allocates twice and one
// written in place allocates nothing once its buffer is warm, and a reader had no program to run
// either shape in. This one registers both, answers two calls through each, and prints what came
// back -- the same bytes -- so the difference is something to copy rather than a sentence to
// trust.
//
// No socket is involved on purpose. What is being shown is the handler contract, so the call is
// the local path a gateway uses; a peer would add framing between the reader and the line they are
// meant to compare.

#include <cstddef>
#include <cstdio>
#include <string_view>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::rpc::RpcServer;

// The shape that hands the reply back. One buffer per reply, which is the default a service
// written in a hurry ends up with.
Expected<Buffer> echo_by_value(std::string_view method, BufferView request) {
    if (method != "Echo") {
        return ErrorCode::METHOD_NOT_FOUND;
    }
    Buffer reply;
    reply.append(request);
    return reply;
}

// The shape that writes into a buffer it is given. The buffer belongs to whoever answers the
// call -- here this program, on a connection the connection -- so its capacity survives across
// replies instead of being allocated again.
Expected<void> echo_in_place(std::string_view method, BufferView request, Buffer& out) {
    if (method != "Stored") {
        return ErrorCode::METHOD_NOT_FOUND;
    }
    out.append(std::string_view("stored:"));
    out.append(request);
    return tinyrpc::make_ok();
}

int run() {
    tinyrpc::DefaultReactor reactor;
    if (!reactor.open().has_value()) {
        std::fprintf(stderr, "in_place_echo: cannot open a reactor\n");
        return 1;
    }
    RpcServer server(reactor);
    if (!server.register_service("Echo", echo_by_value).has_value()) {
        std::fprintf(stderr, "in_place_echo: cannot register the by-value service\n");
        return 1;
    }
    if (!server.register_in_place_service("Stored", echo_in_place).has_value()) {
        std::fprintf(stderr, "in_place_echo: cannot register the in-place service\n");
        return 1;
    }

    Buffer request;
    request.append(std::string_view("ping"));

    const Expected<Buffer> by_value = server.invoke_unary("Echo", "Echo", request.view());
    if (!by_value.has_value()) {
        const std::string_view reason = tinyrpc::to_string(by_value.error());
        std::fprintf(stderr, "in_place_echo: by-value call failed: %.*s\n",
                     static_cast<int>(reason.size()), reason.data());
        return 1;
    }
    std::printf("by value:  %s\n", by_value.value().to_string().c_str());

    // One buffer for both calls: the second reply reuses the storage the first one grew.
    Buffer kept;
    for (int call = 1; call <= 2; ++call) {
        const Expected<void> served =
            server.invoke_unary_into("Stored", "Stored", request.view(), kept);
        if (!served.has_value()) {
            const std::string_view reason = tinyrpc::to_string(served.error());
            std::fprintf(stderr, "in_place_echo: in-place call %d failed: %.*s\n", call,
                         static_cast<int>(reason.size()), reason.data());
            return 1;
        }
        std::printf("in place:  %s (call %d, %zu bytes of capacity kept)\n",
                    kept.to_string().c_str(), call, kept.capacity());
    }
    return 0;
}

}  // namespace

int main() {
    return run();
}
