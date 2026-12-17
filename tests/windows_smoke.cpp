// Native Windows end-to-end smoke test for the upper network layer.
//
// It exercises the same path as the POSIX RPC tests: Winsock listener, IOCP
// completion reactor/driver, Connection framing, RpcServer dispatch and the
// synchronous RpcChannel client. It intentionally does not depend on gtest so it
// can run on every Windows CI job (MSVC, MinGW and Cygwin) without test extras.

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

#include <iostream>
#include <string_view>
#include <thread>

int main() {
    tinyrpc::DefaultReactor reactor;
    if (!reactor.open().has_value()) {
        std::cerr << "reactor open failed\n";
        return 1;
    }
    tinyrpc::rpc::RpcServer server(reactor);
    const tinyrpc::Expected<void> registered = server.register_service(
        "Echo",
        [](std::string_view method,
           tinyrpc::BufferView request) -> tinyrpc::Expected<tinyrpc::Buffer> {
            if (method != "Echo") {
                return tinyrpc::ErrorCode::METHOD_NOT_FOUND;
            }
            tinyrpc::Buffer response;
            response.append(std::string_view("pong:"));
            response.append(request);
            return response;
        });
    if (!registered.has_value()) {
        std::cerr << "register failed: " << std::string(tinyrpc::to_string(registered.error()))
                  << "\n";
        return 1;
    }
    const tinyrpc::Expected<void> started = server.start("127.0.0.1", 0);
    if (!started.has_value()) {
        std::cerr << "start failed: " << std::string(tinyrpc::to_string(started.error())) << "\n";
        return 1;
    }
    std::thread loop([&reactor] { (void)reactor.run(); });

    tinyrpc::rpc::RpcChannel channel("127.0.0.1", server.port(), 3000);
    tinyrpc::Buffer request;
    request.append(std::string_view("ping"));
    const auto response = channel.call("Echo", "Echo", request.view());

    // A payload larger than the 64 KiB connection read chunk forces several
    // WSARecv/WSASend completion rounds through the same IOCP connection.
    std::string large(200000, 'x');
    tinyrpc::Buffer large_request;
    large_request.append(std::string_view(large));
    const auto large_response = channel.call("Echo", "Echo", large_request.view());

    reactor.stop();
    if (loop.joinable()) {
        loop.join();
    }
    server.stop();

    if (!response.has_value()) {
        std::cerr << "call failed: " << std::string(tinyrpc::to_string(response.error())) << "\n";
        return 1;
    }
    if (response.value().to_string() != "pong:ping") {
        std::cerr << "unexpected response: " << response.value().to_string() << "\n";
        return 1;
    }
    if (!large_response.has_value()) {
        std::cerr << "large call failed: "
                  << std::string(tinyrpc::to_string(large_response.error())) << "\n";
        return 1;
    }
    const std::string echoed = large_response.value().to_string();
    if (echoed != "pong:" + large) {
        std::cerr << "unexpected large response (size=" << echoed.size() << ")\n";
        return 1;
    }
    std::cout << "windows smoke ok\n";
    return 0;
}