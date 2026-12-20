// The edge policy at the HTTP/1 boundary: a peer past its connection share is refused before a
// transport is built for it, a connection past its request share gets one 429 and is closed,
// and the admin plane both reports and changes those values at runtime.
#include "test_socket_compat.hpp"
#include "tinyrpc/http/admin_server.hpp"
#include "tinyrpc/http/http_server.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <chrono>  // IWYU pragma: keep
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

#include <gtest/gtest.h>

#include "tinyrpc/governance/edge_policy.hpp"
#include "tinyrpc/governance/internal/config_apply.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"

namespace {

using tinyrpc::DefaultReactor;
using tinyrpc::NativeSocket;
using tinyrpc::governance::ConfigApplier;
using tinyrpc::governance::EdgePolicy;
using tinyrpc::governance::EdgePolicyOptions;
using tinyrpc::http::AdminServer;
using tinyrpc::http::AdminServerOptions;
using tinyrpc::http::HttpServer;
using tinyrpc::metrics::Registry;

// Waits for a condition the reactor thread publishes. Every assertion in this file is about
// something that thread does after the call that asked for it, so a fixed sleep would be either
// flaky or slow and a busy wait on a counter would spin the CPU the reactor needs.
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

// Reads until the peer closes or the socket goes quiet for `timeout_ms`. An empty answer is a
// real outcome here: a refused connection is closed before anything is written to it.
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

std::string exchange(NativeSocket fd, std::string_view request, int timeout_ms = 1000) {
    std::size_t offset = 0;
    while (offset < request.size()) {
        const ssize_t sent = tinyrpc::test::send_bytes(
            fd, request.data() + offset, request.size() - offset, tinyrpc::SEND_NO_SIGNAL_FLAGS);
        if (sent <= 0) {
            return std::string();
        }
        offset += static_cast<std::size_t>(sent);
    }
    return drain(fd, timeout_ms);
}

class HttpEdgeQuotaTest : public ::testing::Test {
protected:
    void SetUp() override { ASSERT_TRUE(reactor_.open().has_value()); }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_.reset();
    }

    void start_server(EdgePolicyOptions options) {
        policy_ = std::make_shared<EdgePolicy>(options);
        HttpServer::Options http_options;
        http_options.edge_policy = policy_;
        server_ = std::make_unique<HttpServer>(reactor_, http_options);
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    DefaultReactor reactor_;
    std::shared_ptr<EdgePolicy> policy_;
    std::unique_ptr<HttpServer> server_;
    std::thread loop_;
};

TEST_F(HttpEdgeQuotaTest, RefusesTheConnectionPastThePeerShare) {
    EdgePolicyOptions options;
    options.max_connections_per_peer = 2;
    start_server(options);

    auto first = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
    auto second = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(eventually([this] { return server_->connection_count() == 2; }));

    auto third = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
    ASSERT_TRUE(third.has_value());
    // Nothing is served on it: the refusal happens in accept_pending() while the descriptor is
    // still a bare accepted socket, so the peer reads EOF instead of an HTTP answer.
    const std::string answer = exchange(third->get(), "GET / HTTP/1.1\r\nHost: x\r\n\r\n", 1000);
    EXPECT_TRUE(answer.empty()) << answer;
    EXPECT_EQ(policy_->rejected_connections(), 1U);
    EXPECT_EQ(server_->connection_count(), 2U);
    EXPECT_EQ(policy_->open_connections(), 2U);
}

TEST_F(HttpEdgeQuotaTest, GivesTheQuotaBackWhenTheConnectionEnds) {
    EdgePolicyOptions options;
    options.max_connections_per_peer = 2;
    start_server(options);

    {
        auto first = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
        auto second = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
        ASSERT_TRUE(first.has_value());
        ASSERT_TRUE(second.has_value());
        ASSERT_TRUE(eventually([this] { return server_->connection_count() == 2; }));
    }
    // Both descriptors are gone; the reactor has to notice the EOF before the quota is free
    // again, which is exactly the release path the connections use on every ending.
    ASSERT_TRUE(eventually([this] { return policy_->open_connections() == 0; }));

    auto third = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
    ASSERT_TRUE(third.has_value());
    const std::string answer =
        exchange(third->get(), "GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n", 1000);
    EXPECT_NE(answer.find("404"), std::string::npos) << answer;
    EXPECT_EQ(policy_->rejected_connections(), 0U);
}

TEST_F(HttpEdgeQuotaTest, AnswersOneTooManyRequestsWith429AndCloses) {
    EdgePolicyOptions options;
    // The connection share is off: this case is about the request share, and a peer quota of
    // two sockets would refuse the second connection instead of the second request.
    options.max_connections_per_peer = 0;
    options.requests_per_second = 0.5;
    options.request_burst = 1.0;
    start_server(options);

    auto socket = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
    ASSERT_TRUE(socket.has_value());
    ASSERT_TRUE(eventually([this] { return server_->connection_count() == 1; }));

    const std::string answer =
        exchange(socket->get(),
                 "GET /a HTTP/1.1\r\nHost: x\r\n\r\nGET /b HTTP/1.1\r\nHost: x\r\n\r\n", 1000);
    EXPECT_NE(answer.find("404"), std::string::npos) << answer;
    EXPECT_NE(answer.find("429"), std::string::npos) << answer;
    // One answer, then the connection goes: the peer is asking faster than it reads, so leaving
    // it open would only let it queue the next one.
    EXPECT_NE(answer.find("Connection: close"), std::string::npos) << answer;
    EXPECT_EQ(policy_->rejected_requests(), 1U);
}

class AdminEdgeConfigTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        EdgePolicyOptions options;
        options.max_connections_per_peer = 64;
        policy_ = std::make_shared<EdgePolicy>(options);
        AdminServerOptions admin_options;
        admin_options.auth_token = "s3cret";
        admin_options.edge_policy = policy_;
        admin_ = std::make_unique<AdminServer>(reactor_, registry_, admin_options);
        ASSERT_TRUE(admin_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        admin_->stop();
    }

    std::string post(std::string_view body) const {
        std::string request = "POST /admin/config HTTP/1.0\r\nAuthorization: Bearer s3cret\r\n";
        request += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
        request += body;
        auto socket = tinyrpc::connect_tcp("127.0.0.1", admin_->port(), 1000);
        if (!socket.has_value()) {
            return std::string();
        }
        return exchange(socket->get(), request, 1000);
    }

    std::string get_config() const {
        auto socket = tinyrpc::connect_tcp("127.0.0.1", admin_->port(), 1000);
        if (!socket.has_value()) {
            return std::string();
        }
        return exchange(socket->get(),
                        "GET /admin/config HTTP/1.0\r\nAuthorization: Bearer s3cret\r\n\r\n", 1000);
    }

    DefaultReactor reactor_;
    Registry registry_;
    std::shared_ptr<EdgePolicy> policy_;
    std::unique_ptr<AdminServer> admin_;
    std::thread loop_;
};

TEST_F(AdminEdgeConfigTest, RendersTheSeededPolicyValues) {
    // The snapshot starts empty and grows one key per POST, so an operator looking for the
    // switch has to be able to read it before they have ever written it.
    const std::string rendered = get_config();
    EXPECT_NE(rendered.find("\"edge_policy.enabled\":true"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("\"edge_policy.max_connections_per_peer\":64"), std::string::npos)
        << rendered;
    EXPECT_NE(rendered.find("\"edge_policy.requests_per_second\":0.000000"), std::string::npos)
        << rendered;
}

TEST_F(AdminEdgeConfigTest, AdoptsTheKeysThroughTheApplier) {
    auto applier = std::make_shared<ConfigApplier>();
    tinyrpc::governance::internal::attach_edge_policy(*applier, policy_);
    admin_->set_config_applier(applier);

    const std::string response = post(
        "{\"edge_policy.enabled\":false,\"edge_policy.max_connections_per_peer\":8,"
        "\"edge_policy.requests_per_second\":2.5}");
    EXPECT_NE(response.find("\"adopted\":3"), std::string::npos) << response;
    // Adopted, not merely stored: the object the server enforces from is what changed.
    EXPECT_FALSE(policy_->enabled());
    EXPECT_EQ(policy_->options().max_connections_per_peer, 8U);
    EXPECT_DOUBLE_EQ(policy_->options().requests_per_second, 2.5);
}

TEST_F(AdminEdgeConfigTest, ReportsAKeyNoAdopterTakes) {
    // The applier is wired but nothing registered for the edge keys -- an application that
    // installed the policy and forgot attach_edge_policy. The value is stored and the response
    // names the key nobody took, instead of reporting a change no component made.
    auto applier = std::make_shared<ConfigApplier>();
    admin_->set_config_applier(applier);

    const std::string response = post("{\"edge_policy.max_connections_per_peer\":8}");
    EXPECT_NE(response.find("\"adopted\":0"), std::string::npos) << response;
    EXPECT_NE(response.find("\"unadopted\":[\"edge_policy.max_connections_per_peer\"]"),
              std::string::npos)
        << response;
    EXPECT_EQ(policy_->options().max_connections_per_peer, 64U);
}

TEST_F(AdminEdgeConfigTest, RejectsValuesOutsideTheirRange) {
    for (const std::string_view body :
         {std::string_view("{\"edge_policy.enabled\":\"yes\"}"),
          std::string_view("{\"edge_policy.max_connections_per_peer\":-1}"),
          std::string_view("{\"edge_policy.max_connections_per_peer\":65537}"),
          std::string_view("{\"edge_policy.requests_per_second\":-1}"),
          std::string_view("{\"edge_policy.requests_per_second\":\"fast\"}")}) {
        const std::string response = post(body);
        EXPECT_NE(response.find("400"), std::string::npos) << body;
    }
}

}  // namespace
