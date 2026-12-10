#include "tinyrpc/net/connection.hpp"
#include <sys/socket.h>
#include <sys/types.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/net/connection_manager.hpp"
#include "tinyrpc/net/epoll_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace {

using tinyrpc::codec::Frame;
using tinyrpc::codec::FrameHeader;
using tinyrpc::codec::MessageType;
using tinyrpc::codec::RpcStatus;

template <typename Predicate>
bool wait_for(Predicate predicate, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

bool send_all(int fd, tinyrpc::BufferView data) {
    std::size_t offset = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (offset < data.size() && std::chrono::steady_clock::now() < deadline) {
        const ssize_t sent = ::send(fd, data.data() + offset, data.size() - offset, MSG_NOSIGNAL);
        if (sent > 0) {
            offset += static_cast<std::size_t>(sent);
            continue;
        }
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        if (sent < 0 && errno == EINTR) {
            continue;
        }
        return false;
    }
    return offset == data.size();
}

// Owns the decoded strings so the frame survives the read buffer.
struct ReceivedFrame {
    FrameHeader header;
    std::string service_name;
    std::string method_name;
    std::string payload;
};

// Reads until one complete frame is decoded or the deadline passes.
bool receive_frame(int fd, ReceivedFrame& out) {
    tinyrpc::Buffer incoming;
    std::uint8_t chunk[1024];
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto decoded = tinyrpc::codec::decode_frame(incoming.view());
        if (decoded.has_value()) {
            out.header = decoded->header;
            out.service_name = std::string(decoded->service_name.as_string_view());
            out.method_name = std::string(decoded->method_name.as_string_view());
            out.payload = std::string(decoded->payload.as_string_view());
            return true;
        }
        if (decoded.error() != tinyrpc::ErrorCode::TRUNCATED) {
            return false;
        }
        const ssize_t received = ::recv(fd, chunk, sizeof(chunk), 0);
        if (received > 0) {
            incoming.append(chunk, static_cast<std::size_t>(received));
            continue;
        }
        if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        return false;
    }
    return false;
}

tinyrpc::Buffer encode_request(std::uint64_t request_id, std::string_view payload) {
    tinyrpc::Buffer encoded;
    FrameHeader header;
    header.type = MessageType::UNARY_REQUEST;
    header.request_id = request_id;
    const auto result =
        tinyrpc::codec::encode_frame(header, "echo", "say", tinyrpc::BufferView(payload), encoded);
    EXPECT_TRUE(result.has_value());
    return encoded;
}

tinyrpc::Connection::FrameHandler echo_handler() {
    return [](tinyrpc::Connection& connection, const Frame& frame) {
        if (frame.header.type != MessageType::UNARY_REQUEST) {
            return true;
        }
        FrameHeader header;
        header.type = MessageType::UNARY_RESPONSE;
        header.request_id = frame.header.request_id;
        header.status = RpcStatus::OK;
        return connection.send_frame(header, frame.service_name, frame.method_name, frame.payload)
            .has_value();
    };
}

struct ServerHarness {
    tinyrpc::EpollReactor reactor;
    tinyrpc::ConnectionManager manager;
    std::thread loop;

    explicit ServerHarness(tinyrpc::ConnectionManager::Options options)
        : manager(reactor, echo_handler(), options) {}

    ~ServerHarness() {
        if (loop.joinable()) {
            reactor.stop();
            loop.join();
        }
        manager.stop();
    }

    void run() {
        loop = std::thread([this] { (void)reactor.run(); });
    }
};

TEST(ConnectionTest, EchoesFramesBack) {
    ServerHarness server({16, 5000, 50});
    ASSERT_TRUE(server.reactor.open().has_value());
    ASSERT_TRUE(server.manager.start("127.0.0.1", 0).has_value());
    ASSERT_NE(server.manager.port(), 0);
    server.run();

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.manager.port());
    ASSERT_TRUE(client.has_value());

    tinyrpc::Buffer request = encode_request(7, "payload-bytes");
    ASSERT_TRUE(send_all(client->get(), request.view()));

    ReceivedFrame reply;
    ASSERT_TRUE(receive_frame(client->get(), reply));
    EXPECT_EQ(reply.header.type, MessageType::UNARY_RESPONSE);
    EXPECT_EQ(reply.header.request_id, 7U);
    EXPECT_EQ(reply.service_name, "echo");
    EXPECT_EQ(reply.method_name, "say");
    EXPECT_EQ(reply.payload, "payload-bytes");

    EXPECT_TRUE(wait_for([&server] { return server.manager.accepted_count() == 1; },
                         std::chrono::seconds(2)));
    EXPECT_EQ(server.manager.rejected_count(), 0U);
}

// The transport factory is the seam an encrypted stream will plug into, so the
// plain path has to go through it too: one factory call per accepted peer, and the
// bytes still echo correctly through the transport it returned.
TEST(ConnectionTest, UsesTheConfiguredTransportFactory) {
    std::atomic<int> built{0};
    tinyrpc::ConnectionManager::Options options{16, 5000, 50};
    options.transport_factory = [&built](tinyrpc::FdGuard socket) {
        built.fetch_add(1);
        return std::make_unique<tinyrpc::PlainTransport>(std::move(socket));
    };
    ServerHarness server(options);
    ASSERT_TRUE(server.reactor.open().has_value());
    ASSERT_TRUE(server.manager.start("127.0.0.1", 0).has_value());
    server.run();

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.manager.port());
    ASSERT_TRUE(client.has_value());
    tinyrpc::Buffer request = encode_request(9, "through-the-transport");
    ASSERT_TRUE(send_all(client->get(), request.view()));

    ReceivedFrame reply;
    ASSERT_TRUE(receive_frame(client->get(), reply));
    EXPECT_EQ(reply.payload, "through-the-transport");
    EXPECT_EQ(built.load(), 1);
}

// A factory that cannot build a stream rejects the peer instead of handing the
// connection a dead descriptor.
TEST(ConnectionTest, RejectsAPeerWhenTheFactoryReturnsNothing) {
    tinyrpc::ConnectionManager::Options options{16, 5000, 50};
    options.transport_factory = [](tinyrpc::FdGuard) {
        return std::unique_ptr<tinyrpc::Transport>();
    };
    ServerHarness server(options);
    ASSERT_TRUE(server.reactor.open().has_value());
    ASSERT_TRUE(server.manager.start("127.0.0.1", 0).has_value());
    server.run();

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.manager.port());
    ASSERT_TRUE(client.has_value());
    EXPECT_TRUE(wait_for([&server] { return server.manager.rejected_count() == 1; },
                         std::chrono::seconds(2)));
    EXPECT_EQ(server.manager.accepted_count(), 0U);
}

TEST(ConnectionTest, ClosesOnMalformedFrame) {
    ServerHarness server({16, 5000, 20});
    ASSERT_TRUE(server.reactor.open().has_value());
    ASSERT_TRUE(server.manager.start("127.0.0.1", 0).has_value());
    server.run();

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.manager.port());
    ASSERT_TRUE(client.has_value());

    std::vector<std::uint8_t> garbage(tinyrpc::RPC_FRAME_HEADER_SIZE, 0x5A);
    ASSERT_TRUE(send_all(client->get(), tinyrpc::BufferView(garbage.data(), garbage.size())));

    EXPECT_TRUE(wait_for([&server] { return server.manager.connection_count() == 0; },
                         std::chrono::seconds(2)));
}

TEST(ConnectionTest, EnforcesConnectionLimit) {
    ServerHarness server({2, 5000, 20});
    ASSERT_TRUE(server.reactor.open().has_value());
    ASSERT_TRUE(server.manager.start("127.0.0.1", 0).has_value());
    server.run();

    auto first = tinyrpc::connect_tcp("127.0.0.1", server.manager.port());
    auto second = tinyrpc::connect_tcp("127.0.0.1", server.manager.port());
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(wait_for([&server] { return server.manager.accepted_count() == 2; },
                         std::chrono::seconds(2)));

    auto third = tinyrpc::connect_tcp("127.0.0.1", server.manager.port());
    ASSERT_TRUE(third.has_value());
    EXPECT_TRUE(wait_for([&server] { return server.manager.rejected_count() == 1; },
                         std::chrono::seconds(2)));
    EXPECT_EQ(server.manager.connection_count(), 2U);
}

TEST(ConnectionTest, EvictsIdleConnections) {
    ServerHarness server({16, 80, 20});
    ASSERT_TRUE(server.reactor.open().has_value());
    ASSERT_TRUE(server.manager.start("127.0.0.1", 0).has_value());
    server.run();

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.manager.port());
    ASSERT_TRUE(client.has_value());
    ASSERT_TRUE(wait_for([&server] { return server.manager.connection_count() == 1; },
                         std::chrono::seconds(2)));

    EXPECT_TRUE(wait_for([&server] { return server.manager.connection_count() == 0; },
                         std::chrono::seconds(3)));
    EXPECT_EQ(server.manager.idle_closed_count(), 1U);
}

// A handler that keeps requests outstanding fills the per connection window. At
// the cap the connection stops reading: the peer is pushed back by TCP instead
// of queueing unbounded work, and one answer at a time releases one slot and one
// more buffered frame.
TEST(ConnectionTest, SuspendsReadsWhenTheInflightWindowIsFull) {
    constexpr std::size_t kWindow = tinyrpc::SERVER_MAX_INFLIGHT_PER_CONNECTION;
    std::atomic<std::size_t> handled{0};
    std::atomic<std::uint64_t> connection_id{0};

    tinyrpc::EpollReactor reactor;
    tinyrpc::ConnectionManager manager(
        reactor,
        [&handled, &connection_id](tinyrpc::Connection& connection, const Frame& frame) {
            if (frame.header.type != MessageType::UNARY_REQUEST) {
                return true;
            }
            // Stands in for an async dispatch: the request stays outstanding until
            // the test answers it through the manager.
            connection.note_request_started();
            connection_id.store(connection.id());
            handled.fetch_add(1);
            return true;
        },
        {16, 5000, 50});
    ASSERT_TRUE(reactor.open().has_value());
    ASSERT_TRUE(manager.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    auto client = tinyrpc::connect_tcp("127.0.0.1", manager.port());
    ASSERT_TRUE(client.has_value());

    tinyrpc::Buffer burst;
    for (std::uint64_t id = 1; id <= kWindow + 3; ++id) {
        burst.append(encode_request(id, "x").view());
    }
    ASSERT_TRUE(send_all(client->get(), burst.view()));

    ASSERT_TRUE(
        wait_for([&handled] { return handled.load() == kWindow; }, std::chrono::seconds(2)));
    // Nothing more is decoded while the window is full, even though the rest of
    // the burst is already in the read buffer.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_EQ(handled.load(), kWindow);

    FrameHeader response;
    response.type = MessageType::UNARY_RESPONSE;
    response.request_id = 1;
    const tinyrpc::Buffer empty;
    const std::uint64_t id = connection_id.load();
    reactor.post([&manager, id, response, &empty] {
        (void)manager.send_response(id, response, tinyrpc::BufferView("echo", 4),
                                    tinyrpc::BufferView("say", 3), empty.view());
    });

    EXPECT_TRUE(
        wait_for([&handled] { return handled.load() == kWindow + 1; }, std::chrono::seconds(2)));

    reactor.stop();
    loop.join();
    manager.stop();
}

}  // namespace
