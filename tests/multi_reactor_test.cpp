#include "tinyrpc/rpc/rpc_server.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::rpc::RpcChannel;
using tinyrpc::rpc::RpcServer;

constexpr std::size_t MULTI_REACTOR_COUNT = 4;
constexpr int MULTI_REACTOR_CLIENTS = 4;
constexpr int MULTI_REACTOR_CALLS_PER_CLIENT = 50;

TEST(MultiReactorServerTest, ServesClientsAcrossTheReactorPool) {
    RpcServer server(MULTI_REACTOR_COUNT);
    ASSERT_EQ(server.reactor_count(), MULTI_REACTOR_COUNT);

    const Expected<void> registered = server.register_service(
        "Echo", [](std::string_view method, tinyrpc::BufferView request) -> Expected<Buffer> {
            if (method != "Echo") {
                return ErrorCode::METHOD_NOT_FOUND;
            }
            Buffer response;
            response.append(std::string_view("pong:"));
            response.append(request);
            return response;
        });
    ASSERT_TRUE(registered.has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    ASSERT_NE(server.port(), 0);
    server.start_background();

    std::atomic<int> failed_calls{0};
    std::vector<std::thread> clients;
    clients.reserve(MULTI_REACTOR_CLIENTS);
    for (int client = 0; client < MULTI_REACTOR_CLIENTS; ++client) {
        clients.emplace_back([&server, &failed_calls, client] {
            RpcChannel channel("127.0.0.1", server.port(), 2000);
            Buffer request;
            request.append(std::string_view("ping"));
            for (int call = 0; call < MULTI_REACTOR_CALLS_PER_CLIENT; ++call) {
                const auto reply = channel.call("Echo", "Echo", request.view());
                if (!reply.has_value() || reply.value().to_string() != "pong:ping") {
                    failed_calls.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            }
            (void)client;
        });
    }
    for (std::thread& client : clients) {
        client.join();
    }
    server.stop();

    EXPECT_EQ(failed_calls.load(), 0);
    EXPECT_EQ(server.request_count(),
              static_cast<std::uint64_t>(MULTI_REACTOR_CLIENTS) * MULTI_REACTOR_CALLS_PER_CLIENT);
    EXPECT_EQ(server.failure_count(), 0U);
}

TEST(MultiReactorServerTest, RejectsAnEmptyPool) {
    RpcServer server(0);
    EXPECT_EQ(server.reactor_count(), 0U);
    const auto started = server.start("127.0.0.1", 0);
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error(), ErrorCode::SOCKET_IO_ERROR);
}

TEST(MultiReactorServerTest, SpreadsConnectionsAcrossReactors) {
    RpcServer server(MULTI_REACTOR_COUNT);
    ASSERT_TRUE(server
                    .register_service("Echo",
                                      [](std::string_view, tinyrpc::BufferView request) {
                                          Buffer response;
                                          response.append(request);
                                          return response;
                                      })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    constexpr int connections = 16;
    {
        std::vector<std::unique_ptr<RpcChannel>> channels;
        channels.reserve(connections);
        Buffer request;
        request.append(std::string_view("ping"));
        for (int index = 0; index < connections; ++index) {
            auto channel = std::make_unique<RpcChannel>("127.0.0.1", server.port(), 2000);
            ASSERT_TRUE(channel->call("Echo", "Echo", request.view()).has_value());
            channels.push_back(std::move(channel));
        }
    }
    server.stop();

    std::size_t used_reactors = 0;
    for (std::size_t index = 0; index < server.reactor_count(); ++index) {
        if (server.accepted_count(index) > 0) {
            ++used_reactors;
        }
    }
    EXPECT_EQ(server.accepted_count(), static_cast<std::uint64_t>(connections));
    EXPECT_GE(used_reactors, 2U) << "the dispatcher should spread peers over the pool";
}

TEST(MultiReactorServerTest, SharesOneServiceTableAcrossReactors) {
    RpcServer server(2);
    ASSERT_TRUE(server
                    .register_service("Echo",
                                      [](std::string_view, tinyrpc::BufferView request) {
                                          Buffer response;
                                          response.append(request);
                                          return response;
                                      })
                    .has_value());

    const auto duplicate = server.register_service(
        "Echo", [](std::string_view, tinyrpc::BufferView) -> Expected<Buffer> { return Buffer{}; });
    ASSERT_FALSE(duplicate.has_value());
    EXPECT_EQ(duplicate.error(), ErrorCode::ALREADY_EXISTS);
    EXPECT_EQ(server.service_count(), 1U);
}

}  // namespace
