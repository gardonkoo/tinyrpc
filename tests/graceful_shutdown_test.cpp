#include "test_socket_compat.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <thread>

#include <gtest/gtest.h>

#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::DefaultReactor;
using tinyrpc::Expected;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::HttpServer;
using tinyrpc::rpc::RpcChannel;
using tinyrpc::rpc::RpcServer;
using namespace std::chrono_literals;

bool wait_for(const std::function<bool()>& predicate, std::chrono::milliseconds budget) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(2ms);
    }
    return predicate();
}

std::string http_exchange(std::uint16_t port, std::string_view request) {
    auto socket = tinyrpc::connect_tcp("127.0.0.1", port, 1000);
    if (!socket.has_value()) {
        return std::string();
    }
    std::size_t offset = 0;
    while (offset < request.size()) {
        const ssize_t sent =
            tinyrpc::test::send_bytes(socket->get(), request.data() + offset,
                                      request.size() - offset, tinyrpc::SEND_NO_SIGNAL_FLAGS);
        if (sent <= 0) {
            return std::string();
        }
        offset += static_cast<std::size_t>(sent);
    }
    std::string response;
    char chunk[512];
    for (;;) {
        const ssize_t received = tinyrpc::test::recv_bytes(socket->get(), chunk, sizeof(chunk), 0);
        if (received > 0) {
            response.append(chunk, static_cast<std::size_t>(received));
            continue;
        }
        if (received == 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            pollfd pending{};
            pending.fd = socket->get();
            pending.events = POLLIN;
            if (tinyrpc::test::poll(&pending, 1, 2000) <= 0) {
                break;
            }
            continue;
        }
        break;
    }
    return response;
}

TEST(GracefulShutdownTest, RpcFinishesInFlightRequestBeforeClosing) {
    RpcServer server(1);
    const Expected<void> registered = server.register_service(
        "Slow", [](std::string_view, tinyrpc::BufferView) -> Expected<Buffer> {
            std::this_thread::sleep_for(300ms);
            Buffer response;
            response.append(std::string_view("done"));
            return response;
        });
    ASSERT_TRUE(registered.has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    std::atomic<bool> answered{false};
    std::thread caller([&] {
        RpcChannel channel("127.0.0.1", server.port(), 5000);
        Buffer request;
        const auto response = channel.call("Slow", "Slow", request.view());
        answered = response.has_value() && response.value().to_string() == "done";
    });
    ASSERT_TRUE(wait_for([&] { return server.request_count() >= 1; }, 3000ms));

    const auto begin = std::chrono::steady_clock::now();
    server.shutdown(2000ms);
    const auto elapsed = std::chrono::steady_clock::now() - begin;
    caller.join();

    EXPECT_TRUE(answered.load());
    EXPECT_TRUE(server.draining());
    EXPECT_LT(elapsed, 1500ms);
    EXPECT_EQ(server.inflight_requests(), 0U);

    RpcChannel after("127.0.0.1", server.port(), 300);
    Buffer request;
    EXPECT_FALSE(after.call("Slow", "Slow", request.view()).has_value());
}

TEST(GracefulShutdownTest, RpcRejectsRequestsWhileDraining) {
    RpcServer server(1);
    ASSERT_TRUE(
        server
            .register_service("Echo",
                              [](std::string_view, tinyrpc::BufferView) -> Expected<Buffer> {
                                  Buffer response;
                                  response.append(std::string_view("pong"));
                                  return response;
                              })
            .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    server.shutdown(100ms);
    RpcChannel channel("127.0.0.1", server.port(), 300);
    Buffer request;
    const auto response = channel.call("Echo", "Echo", request.view());
    EXPECT_FALSE(response.has_value());
}

TEST(GracefulShutdownTest, RpcShutdownIsIdempotent) {
    RpcServer server(1);
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();
    server.shutdown(200ms);

    const auto begin = std::chrono::steady_clock::now();
    server.shutdown(2000ms);
    const auto elapsed = std::chrono::steady_clock::now() - begin;
    EXPECT_LT(elapsed, 100ms);
}

TEST(GracefulShutdownTest, HttpDrainsSlowResponseAndThenRejects) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    HttpServer http(reactor);
    (void)http.route(tinyrpc::http::HttpMethod::GET, "/slow", [](const HttpRequest&) {
        std::this_thread::sleep_for(250ms);
        HttpResponse response;
        response.body = "slow-done";
        return response;
    });
    ASSERT_TRUE(http.start("127.0.0.1", 0).has_value());
    std::thread loop([&] { (void)reactor.run(); });

    std::string body;
    std::thread client([&] { body = http_exchange(http.port(), "GET /slow HTTP/1.0\r\n\r\n"); });
    ASSERT_TRUE(wait_for([&] { return http.active_requests() >= 1; }, 3000ms));

    const auto begin = std::chrono::steady_clock::now();
    http.drain(2000ms);
    const auto elapsed = std::chrono::steady_clock::now() - begin;
    client.join();

    EXPECT_NE(body.find("slow-done"), std::string::npos);
    EXPECT_LT(elapsed, 1500ms);

    const std::string rejected = http_exchange(http.port(), "GET /slow HTTP/1.0\r\n\r\n");
    EXPECT_NE(rejected.find("503"), std::string::npos);

    // HttpServer::stop() unregisters descriptors and frees connections, so the
    // reactor loop must be stopped and joined first.
    reactor.stop();
    loop.join();
    http.stop();
}

}  // namespace
