// The edge policy at the native listener: the accept path, the read path and the request path.
// Each refusal has its own answer -- a socket over the peer share is closed before a transport is
// built, a request over the connection's rate is answered and the connection stays, and a
// connection that falls behind its read budget is closed mid-frame -- and these cases pin the
// three apart so one of them cannot quietly become another.
#include <cerrno>  // IWYU pragma: keep

#include <chrono>  // IWYU pragma: keep
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <gtest/gtest.h>

#include "test_socket_compat.hpp"
#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/governance/edge_policy.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/rpc/rpc_client.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::NativeSocket;
using tinyrpc::codec::FrameHeader;
using tinyrpc::codec::MessageType;
using tinyrpc::governance::EdgePolicy;
using tinyrpc::governance::EdgePolicyOptions;
using tinyrpc::rpc::RpcClient;
using tinyrpc::rpc::RpcServer;

// Waits for what the reactor thread publishes, because every assertion here is about something
// that thread does after the call that asked for it. A fixed sleep would be either flaky or slow.
template <typename Predicate>
bool eventually(Predicate predicate, int timeout_ms = 2000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return predicate();
}

// Reads until the peer closes or the socket goes quiet. An empty answer is a real outcome: a
// refused socket is closed before anything is written to it.
std::string drain(NativeSocket fd, int timeout_ms) {
    std::string response;
    char chunk[1024];
    for (;;) {
        const ssize_t received = tinyrpc::test::recv_bytes(fd, chunk, sizeof(chunk), 0);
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
            pending.fd = fd;
            pending.events = POLLIN;
            if (tinyrpc::test::poll(&pending, 1, timeout_ms) <= 0) {
                break;
            }
            continue;
        }
        // A reset counts as "the peer sent nothing": the close raced the client's own bytes.
        break;
    }
    return response;
}

bool send_all(NativeSocket fd, std::string_view bytes) {
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const auto sent = tinyrpc::test::send_bytes(
            fd, bytes.data() + offset, bytes.size() - offset, tinyrpc::SEND_NO_SIGNAL_FLAGS);
        if (sent <= 0) {
            return false;
        }
        offset += static_cast<std::size_t>(sent);
    }
    return true;
}

std::string encode_request(std::uint64_t request_id, std::string_view payload) {
    Buffer encoded;
    FrameHeader header;
    header.type = MessageType::UNARY_REQUEST;
    header.request_id = request_id;
    const auto result =
        tinyrpc::codec::encode_frame(header, "Echo", "Echo", BufferView(payload), encoded);
    EXPECT_TRUE(result.has_value());
    return std::string(reinterpret_cast<const char*>(encoded.data()), encoded.size());
}

class RpcEdgePolicyTest : public ::testing::Test {
protected:
    void SetUp() override { ASSERT_TRUE(reactor_.open().has_value()); }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_.reset();
    }

    void start_server(EdgePolicyOptions policy_options) {
        policy_ = std::make_shared<EdgePolicy>(policy_options);
        RpcServer::Options options;
        options.edge_policy = policy_;
        server_ = std::make_unique<RpcServer>(reactor_, options);
        ASSERT_TRUE(server_
                        ->register_service(
                            "Echo",
                            [](std::string_view method, BufferView request) -> Expected<Buffer> {
                                if (method != "Echo") {
                                    return ErrorCode::METHOD_NOT_FOUND;
                                }
                                Buffer response;
                                response.append(request);
                                return response;
                            })
                        .has_value());
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    // A client that owns one connection to this server, so a quota is measured against the
    // sockets the test believes it opened.
    void connect_client(RpcClient& target) {
        ASSERT_TRUE(target.add_node("echo", "127.0.0.1", server_->port()).has_value());
    }

    DefaultReactor reactor_;
    std::shared_ptr<EdgePolicy> policy_;
    std::unique_ptr<RpcServer> server_;
    std::thread loop_;
};

Buffer payload_of(std::string_view text) {
    Buffer buffer;
    buffer.append(text);
    return buffer;
}

TEST_F(RpcEdgePolicyTest, RefusesTheSocketPastThePeerShare) {
    EdgePolicyOptions policy_options;
    policy_options.max_connections_per_peer = 2;
    start_server(policy_options);

    RpcClient first;
    RpcClient second;
    connect_client(first);
    connect_client(second);
    const Buffer request = payload_of("hello");
    ASSERT_TRUE(first.call("Echo", "Echo", request.view()).has_value());
    ASSERT_TRUE(second.call("Echo", "Echo", request.view()).has_value());
    ASSERT_TRUE(eventually([this] { return policy_->open_connections() == 2; }));

    // A third socket from the same peer is refused while it is still a bare accepted descriptor,
    // so it reads EOF rather than a reply: no handshake, no transport, nothing served.
    auto third = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
    ASSERT_TRUE(third.has_value());
    EXPECT_TRUE(drain(third->get(), 500).empty());
    EXPECT_TRUE(eventually([this] { return policy_->rejected_connections() == 1; }));
    EXPECT_EQ(policy_->open_connections(), 2U);
}

TEST_F(RpcEdgePolicyTest, AnswersTheRequestPastTheConnectionRateAndKeepsTheConnection) {
    EdgePolicyOptions policy_options;
    // One socket per peer is not the subject here; a peer quota would refuse the second
    // connection instead of the second request.
    policy_options.max_connections_per_peer = 0;
    policy_options.requests_per_second = 0.5;
    policy_options.request_burst = 1.0;
    start_server(policy_options);

    RpcClient one;
    connect_client(one);
    const Buffer request = payload_of("first");
    ASSERT_TRUE(one.call("Echo", "Echo", request.view()).has_value());
    ASSERT_EQ(server_->request_count(), 1U);

    const auto refused = one.call("Echo", "Echo", request.view());
    ASSERT_FALSE(refused.has_value());
    // RESOURCE_EXHAUSTED is what this protocol says for a spent budget: the peer can tell it
    // from a server that is going away, which is still answered with OVERLOADED.
    EXPECT_EQ(refused.error(), ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_EQ(policy_->rejected_requests(), 1U);
    // The refused request never reached a handler, and the connection it arrived on is still
    // there: a peer over its share is not a peer to hang up on.
    EXPECT_EQ(server_->request_count(), 1U);
    EXPECT_EQ(policy_->open_connections(), 1U);
}

TEST_F(RpcEdgePolicyTest, ClosesTheConnectionThatFallsBehindItsReadBudget) {
    EdgePolicyOptions policy_options;
    policy_options.min_read_rate_bytes_per_second = 10U * 1024U * 1024U;
    policy_options.read_progress_grace_ms = 1;
    start_server(policy_options);

    auto socket = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
    ASSERT_TRUE(socket.has_value());
    const std::string request = encode_request(7, "slow");
    ASSERT_GT(request.size(), 8U);

    // The first half opens the transfer; the second arrives late enough that the average over
    // the window is far below the budget.
    ASSERT_TRUE(send_all(socket->get(), std::string_view(request).substr(0, 8)));
    ASSERT_TRUE(eventually([this] { return policy_->open_connections() == 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ASSERT_TRUE(send_all(socket->get(), std::string_view(request).substr(8)));

    // Closed without an answer, and the frame it was in the middle of is never handed on: a
    // verdict about the peer is not a verdict about its request.
    EXPECT_TRUE(drain(socket->get(), 1000).empty());
    EXPECT_TRUE(eventually([this] { return policy_->slow_clients_closed() == 1; }));
    EXPECT_EQ(server_->request_count(), 0U);
}

}  // namespace
