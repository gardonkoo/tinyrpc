// The edge policy at the boundaries that accept a socket: HTTP/1, HTTP/2 and the mux that hands
// one over to either. A peer past its connection share is refused before a transport is built
// for it, a connection past its request share gets one refusal and is closed or shed, and the
// admin plane both reports and changes those values at runtime.
#include "test_socket_compat.hpp"
#include "tinyrpc/http/admin_server.hpp"
#include "tinyrpc/http/http_server.hpp"
#include "tinyrpc/http/protocol_mux.hpp"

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
#include "tinyrpc/http2/client.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/internal/frame.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::NativeSocket;
using tinyrpc::governance::ConfigApplier;
using tinyrpc::governance::EdgePolicy;
using tinyrpc::governance::EdgePolicyOptions;
using tinyrpc::http::AdminServer;
using tinyrpc::http::AdminServerOptions;
using tinyrpc::http::HttpServer;
using tinyrpc::http::ProtocolMux;
using tinyrpc::http2::Client;
using tinyrpc::http2::GrpcReply;
using tinyrpc::http2::GrpcRequest;
using tinyrpc::http2::GrpcStatus;
using tinyrpc::http2::Http2Server;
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

class Http2EdgeQuotaTest : public ::testing::Test {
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
        Http2Server::Options h2_options;
        h2_options.edge_policy = policy_;
        // No idle sweep: these cases end their connections themselves, and a sweep would close
        // the silent socket a case is holding open on purpose.
        h2_options.idle_timeout_ms = 0;
        server_ = std::make_unique<Http2Server>(reactor_, h2_options);
        server_->route("/echo/Echo", [](const GrpcRequest& request) {
            GrpcReply reply;
            reply.message = request.message;
            return reply;
        });
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    DefaultReactor reactor_;
    std::shared_ptr<EdgePolicy> policy_;
    std::unique_ptr<Http2Server> server_;
    std::thread loop_;
};

TEST_F(Http2EdgeQuotaTest, RefusesTheConnectionPastThePeerShare) {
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
    // Nothing is served on it, not even our SETTINGS: the refusal happens while the descriptor
    // is still a bare accepted socket, so the peer reads EOF.
    EXPECT_TRUE(drain(third->get(), 500).empty());
    EXPECT_EQ(policy_->rejected_connections(), 1U);
    EXPECT_EQ(server_->connection_count(), 2U);
    EXPECT_EQ(policy_->open_connections(), 2U);
}

TEST_F(Http2EdgeQuotaTest, GivesTheQuotaBackWhenTheConnectionEnds) {
    EdgePolicyOptions options;
    options.max_connections_per_peer = 1;
    start_server(options);

    {
        auto first = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
        ASSERT_TRUE(first.has_value());
        ASSERT_TRUE(eventually([this] { return policy_->open_connections() == 1; }));
    }
    // The release happens in close(), so it does not wait for the accept that would reap the
    // erased connection out of the server's own map.
    ASSERT_TRUE(eventually([this] { return policy_->open_connections() == 0; }));

    auto second = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(eventually([this] { return policy_->open_connections() == 1; }));
    EXPECT_EQ(policy_->rejected_connections(), 0U);
}

TEST_F(Http2EdgeQuotaTest, ShedsOneTooManyCallsWithResourceExhausted) {
    EdgePolicyOptions options;
    // The connection share is off: this case is about the call share, and a peer quota would
    // refuse the connection instead of the call.
    options.max_connections_per_peer = 0;
    options.requests_per_second = 0.5;
    options.request_burst = 1.0;
    start_server(options);

    Client client;
    const auto connected = client.connect("127.0.0.1", server_->port());
    ASSERT_TRUE(connected.has_value()) << tinyrpc::to_string(connected.error());
    const auto accepted = client.unary("/echo/Echo", BufferView(std::string_view("one")));
    ASSERT_TRUE(accepted.has_value()) << tinyrpc::to_string(accepted.error());
    EXPECT_EQ(accepted.value().status, GrpcStatus::Ok);

    const auto shed = client.unary("/echo/Echo", BufferView(std::string_view("two")));
    ASSERT_TRUE(shed.has_value()) << tinyrpc::to_string(shed.error());
    // A gRPC status rather than a reset: the call never ran, the peer is owed that answer, and
    // RESOURCE_EXHAUSTED is the one that says it may be retried somewhere else.
    EXPECT_EQ(shed.value().status, GrpcStatus::ResourceExhausted);
    EXPECT_EQ(policy_->rejected_requests(), 1U);
    // The connection survives. Only the HTTP/1 path closes on a spent request share, because
    // there a refusal cannot be told apart from a pipelining burst on the same connection.
    EXPECT_TRUE(client.connected());
}

class MuxEdgeQuotaTest : public ::testing::Test {
protected:
    void SetUp() override { ASSERT_TRUE(reactor_.open().has_value()); }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        mux_.reset();
        http2_.reset();
        http1_.reset();
    }

    // One policy for the listener and both version servers. A peer that spends its share on
    // sockets which never say which version they speak must not find that share again once one
    // of them does, so the mux counts from accept to handover and the handover moves the charge.
    void start_mux(EdgePolicyOptions options, std::uint32_t decision_timeout_ms = 60000) {
        policy_ = std::make_shared<EdgePolicy>(options);
        http1_ = std::make_unique<HttpServer>(reactor_);
        http1_->set_edge_policy(policy_);
        Http2Server::Options h2_options;
        h2_options.edge_policy = policy_;
        h2_options.idle_timeout_ms = 0;
        http2_ = std::make_unique<Http2Server>(reactor_, h2_options);
        http2_->route("/echo/Echo", [](const GrpcRequest& request) {
            GrpcReply reply;
            reply.message = request.message;
            return reply;
        });
        ProtocolMux::Options mux_options;
        mux_options.edge_policy = policy_;
        mux_options.decision_timeout_ms = decision_timeout_ms;
        mux_ = std::make_unique<ProtocolMux>(reactor_, mux_options);
        mux_->use_http1(*http1_);
        mux_->use_http2(*http2_);
        ASSERT_TRUE(mux_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    DefaultReactor reactor_;
    std::shared_ptr<EdgePolicy> policy_;
    std::unique_ptr<HttpServer> http1_;
    std::unique_ptr<Http2Server> http2_;
    std::unique_ptr<ProtocolMux> mux_;
    std::thread loop_;
};

TEST_F(MuxEdgeQuotaTest, RefusesTheUndecidedConnectionPastThePeerShare) {
    EdgePolicyOptions options;
    options.max_connections_per_peer = 2;
    start_mux(options);

    // Silent sockets: they are exactly what the mux would otherwise hold until its decision
    // deadline, which is a whole minute of one descriptor each.
    auto first = tinyrpc::connect_tcp("127.0.0.1", mux_->port(), 1000);
    auto second = tinyrpc::connect_tcp("127.0.0.1", mux_->port(), 1000);
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(eventually([this] { return mux_->pending_count() == 2; }));
    ASSERT_TRUE(eventually([this] { return policy_->open_connections() == 2; }));

    auto third = tinyrpc::connect_tcp("127.0.0.1", mux_->port(), 1000);
    ASSERT_TRUE(third.has_value());
    EXPECT_TRUE(drain(third->get(), 500).empty());
    EXPECT_EQ(policy_->rejected_connections(), 1U);
    EXPECT_EQ(mux_->pending_count(), 2U);
}

TEST_F(MuxEdgeQuotaTest, HandsTheChargeOverInsteadOfCountingItTwice) {
    EdgePolicyOptions options;
    options.max_connections_per_peer = 4;
    start_mux(options);

    Client client;
    const auto connected = client.connect("127.0.0.1", mux_->port());
    ASSERT_TRUE(connected.has_value()) << tinyrpc::to_string(connected.error());
    const auto result = client.unary("/echo/Echo", BufferView(std::string_view("hi")));
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(result.value().message, "hi");

    EXPECT_TRUE(eventually([this] { return mux_->pending_count() == 0; }));
    EXPECT_EQ(mux_->http2_connection_count(), 1U);
    // One socket, one charge: the handover moved the accounting rather than admitting again.
    EXPECT_EQ(policy_->open_connections(), 1U);

    client.close();
    EXPECT_TRUE(eventually([this] { return policy_->open_connections() == 0; }));
}

TEST_F(MuxEdgeQuotaTest, GivesTheShareBackWhenTheDecisionTimesOut) {
    EdgePolicyOptions options;
    options.max_connections_per_peer = 4;
    start_mux(options, 200);

    auto silent = tinyrpc::connect_tcp("127.0.0.1", mux_->port(), 1000);
    ASSERT_TRUE(silent.has_value());
    ASSERT_TRUE(eventually([this] { return policy_->open_connections() == 1; }));
    // The deadline drops the socket and the share with it: a peer cannot accumulate descriptors
    // by never speaking.
    EXPECT_TRUE(eventually([this] { return policy_->open_connections() == 0; }, 5000));
    EXPECT_GE(mux_->refused_connection_count(), 1U);
    EXPECT_EQ(mux_->pending_count(), 0U);
}

// Two servers, one policy. The regression this guards: each server numbers its own sockets from
// one, so an id chosen by the caller collides in the policy's table, the second admit reads as
// "already charged", and the second peer's socket is free -- while its release pays off the
// first peer's debt. The ids come from the policy, so the table cannot be shared by accident.
class EdgeSharedPolicyTest : public ::testing::Test {
protected:
    void SetUp() override { ASSERT_TRUE(reactor_.open().has_value()); }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        http2_.reset();
        http1_.reset();
    }

    DefaultReactor reactor_;
    std::shared_ptr<EdgePolicy> policy_;
    std::unique_ptr<HttpServer> http1_;
    std::unique_ptr<Http2Server> http2_;
    std::thread loop_;
};

TEST_F(EdgeSharedPolicyTest, CountsWhatEachAcceptPointAdmitted) {
    EdgePolicyOptions options;
    options.max_connections_per_peer = 4;
    policy_ = std::make_shared<EdgePolicy>(options);

    http1_ = std::make_unique<HttpServer>(reactor_);
    http1_->set_edge_policy(policy_);
    Http2Server::Options h2_options;
    h2_options.edge_policy = policy_;
    h2_options.idle_timeout_ms = 0;
    http2_ = std::make_unique<Http2Server>(reactor_, h2_options);
    ASSERT_TRUE(http1_->start("127.0.0.1", 0).has_value());
    ASSERT_TRUE(http2_->start("127.0.0.1", 0).has_value());
    loop_ = std::thread([this] { (void)reactor_.run(); });

    auto over_http1 = tinyrpc::connect_tcp("127.0.0.1", http1_->port(), 1000);
    ASSERT_TRUE(over_http1.has_value());
    ASSERT_TRUE(eventually([this] { return http1_->connection_count() == 1; }));
    {
        auto over_http2 = tinyrpc::connect_tcp("127.0.0.1", http2_->port(), 1000);
        ASSERT_TRUE(over_http2.has_value());
        ASSERT_TRUE(eventually([this] { return http2_->connection_count() == 1; }));
        // Two sockets, two charges. With caller-chosen ids this would read as one.
        EXPECT_EQ(policy_->open_connections(), 2U);
    }
    EXPECT_TRUE(eventually([this] { return policy_->open_connections() == 1; }));
}

// The read budget against a real socket. The idle wheel is re-armed by every partial request, so a
// peer that sends a header block a byte at a time holds the connection for as long as it likes;
// these cases drive such a client and read what the server did with it.
class HttpReadProgressTest : public ::testing::Test {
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

// A budget no honest client on loopback could miss: a hundred kilobytes a second, measured over a
// window of a tenth of a second.
EdgePolicyOptions read_budget_options() {
    EdgePolicyOptions options;
    // The connection share is off. Every request in these cases comes from the same peer, so a
    // quota would refuse the second case's socket instead of the pace being measured.
    options.max_connections_per_peer = 0;
    options.min_read_rate_bytes_per_second = 100000;
    options.read_progress_grace_ms = 100;
    return options;
}

TEST_F(HttpReadProgressTest, ClosesADribblingRequest) {
    start_server(read_budget_options());

    auto socket = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
    ASSERT_TRUE(socket.has_value());
    ASSERT_TRUE(eventually([this] { return server_->connection_count() == 1; }));

    // A header block that will never be finished at this pace, one byte every ten milliseconds.
    const std::string header = "GET / HTTP/1.1\r\nHost: x\r\nX-Slow: ";
    ASSERT_GT(tinyrpc::test::send_bytes(socket->get(), header.data(), header.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              0);
    for (int index = 0; index < 60; ++index) {
        // Stop sending the moment the server says something: a write into a socket the server has
        // already closed resets the connection and would take the 408 down with it.
        pollfd ready{};
        ready.fd = socket->get();
        ready.events = POLLIN;
        if (tinyrpc::test::poll(&ready, 1, 0) > 0) {
            break;
        }
        const char filler = 'a';
        if (tinyrpc::test::send_bytes(socket->get(), &filler, 1, tinyrpc::SEND_NO_SIGNAL_FLAGS) <=
            0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const std::string answer = drain(socket->get(), 1000);
    EXPECT_NE(answer.find("408"), std::string::npos) << answer;
    EXPECT_TRUE(eventually([this] { return policy_->slow_clients_closed() == 1; }));
    EXPECT_TRUE(eventually([this] { return policy_->open_connections() == 0; }));
    // Refused for its pace alone: neither of the other two budgets was in play.
    EXPECT_EQ(policy_->rejected_connections(), 0U);
    EXPECT_EQ(policy_->rejected_requests(), 0U);
}

TEST_F(HttpReadProgressTest, AnswersARequestThatArrivesAtOnce) {
    start_server(read_budget_options());

    auto socket = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
    ASSERT_TRUE(socket.has_value());
    ASSERT_TRUE(eventually([this] { return server_->connection_count() == 1; }));
    const std::string answer =
        exchange(socket->get(), "GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n", 1000);
    EXPECT_NE(answer.find("404"), std::string::npos) << answer;
    EXPECT_EQ(policy_->slow_clients_closed(), 0U);
}

TEST_F(HttpReadProgressTest, IgnoresThePaceByDefault) {
    // No budget: the default, and the reason the judgement is opt in -- a client on a slow link is
    // still worth serving. The connection must survive a pace that the case above closes.
    EdgePolicyOptions options;
    options.max_connections_per_peer = 0;
    start_server(options);

    auto socket = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
    ASSERT_TRUE(socket.has_value());
    ASSERT_TRUE(eventually([this] { return server_->connection_count() == 1; }));

    const std::string header = "GET / HTTP/1.1\r\nHost: x\r\nX-Slow: ";
    ASSERT_GT(tinyrpc::test::send_bytes(socket->get(), header.data(), header.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              0);
    for (int index = 0; index < 20; ++index) {
        const char filler = 'a';
        (void)tinyrpc::test::send_bytes(socket->get(), &filler, 1, tinyrpc::SEND_NO_SIGNAL_FLAGS);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    // Finishing the request now is the assertion: a closed connection could not answer it.
    const std::string answer = exchange(socket->get(), "done\r\n\r\n", 1000);
    EXPECT_NE(answer.find("404"), std::string::npos) << answer;
    EXPECT_EQ(policy_->slow_clients_closed(), 0U);
}

// The window is one transfer long. After a reply the peer owes nothing, and the time it spends
// idle is not part of any average: a keep-alive client that comes back a while later is judged on
// the request it brings with it.
TEST_F(HttpReadProgressTest, RestartsTheWindowBetweenRequests) {
    start_server(read_budget_options());

    auto socket = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
    ASSERT_TRUE(socket.has_value());
    ASSERT_TRUE(eventually([this] { return server_->connection_count() == 1; }));

    const std::string first = exchange(socket->get(), "GET /a HTTP/1.1\r\nHost: x\r\n\r\n", 1000);
    EXPECT_NE(first.find("404"), std::string::npos) << first;
    // Longer than the window, so the cumulative average would be a few bytes per second.
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    const std::string second =
        exchange(socket->get(), "GET /b HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n", 1000);
    EXPECT_NE(second.find("404"), std::string::npos) << second;
    EXPECT_EQ(second.find("408"), std::string::npos) << second;
    EXPECT_EQ(policy_->slow_clients_closed(), 0U);
}

class Http2ReadProgressTest : public ::testing::Test {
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
        Http2Server::Options h2_options;
        h2_options.edge_policy = policy_;
        // No idle sweep: this fixture is about the pace of a peer that is still sending, and the
        // sweep's own bounds would blur which rule closed the connection.
        h2_options.idle_timeout_ms = 0;
        server_ = std::make_unique<Http2Server>(reactor_, h2_options);
        server_->route("/echo/Echo", [](const GrpcRequest& request) {
            GrpcReply reply;
            reply.message = request.message;
            return reply;
        });
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    DefaultReactor reactor_;
    std::shared_ptr<EdgePolicy> policy_;
    std::unique_ptr<Http2Server> server_;
    std::thread loop_;
};

TEST_F(Http2ReadProgressTest, ClosesADribblingPreface) {
    start_server(read_budget_options());

    auto socket = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
    ASSERT_TRUE(socket.has_value());
    ASSERT_TRUE(eventually([this] { return server_->connection_count() == 1; }));

    // Four bytes of the preface, then one at a time. The bytes stay correct on purpose: a
    // mismatched preface would be closed by the protocol rule and this case would pass for the
    // wrong reason.
    const std::string_view preface = ::tinyrpc::http2::internal::CLIENT_PREFACE;
    ASSERT_GT(
        tinyrpc::test::send_bytes(socket->get(), preface.data(), 4, tinyrpc::SEND_NO_SIGNAL_FLAGS),
        0);
    for (std::size_t index = 4; index < preface.size(); ++index) {
        if (tinyrpc::test::send_bytes(socket->get(), preface.data() + index, 1,
                                      tinyrpc::SEND_NO_SIGNAL_FLAGS) <= 0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(eventually([this] { return policy_->slow_clients_closed() == 1; }));
    EXPECT_TRUE(eventually([this] { return policy_->open_connections() == 0; }));
}

TEST_F(Http2ReadProgressTest, KeepsAWellBehavedConnection) {
    start_server(read_budget_options());

    Client client;
    const auto connected = client.connect("127.0.0.1", server_->port());
    ASSERT_TRUE(connected.has_value()) << tinyrpc::to_string(connected.error());
    const auto result = client.unary("/echo/Echo", BufferView(std::string_view("hi")));
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(result.value().status, GrpcStatus::Ok);
    EXPECT_EQ(result.value().message, "hi");
    EXPECT_EQ(policy_->slow_clients_closed(), 0U);
    EXPECT_TRUE(client.connected());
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
    // The read budget is off by default, and an operator has to be able to see that before writing
    // anything: the grace is seeded beside it so the two are read as one setting.
    EXPECT_NE(rendered.find("\"edge_policy.min_read_rate_bytes_per_second\":0"), std::string::npos)
        << rendered;
    EXPECT_NE(rendered.find("\"edge_policy.read_progress_grace_ms\":10000"), std::string::npos)
        << rendered;
}

TEST_F(AdminEdgeConfigTest, AdoptsTheKeysThroughTheApplier) {
    auto applier = std::make_shared<ConfigApplier>();
    tinyrpc::governance::internal::attach_edge_policy(*applier, policy_);
    admin_->set_config_applier(applier);

    const std::string response = post(
        "{\"edge_policy.enabled\":false,\"edge_policy.max_connections_per_peer\":8,"
        "\"edge_policy.requests_per_second\":2.5,"
        "\"edge_policy.min_read_rate_bytes_per_second\":4096,"
        "\"edge_policy.read_progress_grace_ms\":2500}");
    EXPECT_NE(response.find("\"adopted\":5"), std::string::npos) << response;
    // Adopted, not merely stored: the object the server enforces from is what changed.
    EXPECT_FALSE(policy_->enabled());
    EXPECT_EQ(policy_->options().max_connections_per_peer, 8U);
    EXPECT_DOUBLE_EQ(policy_->options().requests_per_second, 2.5);
    EXPECT_EQ(policy_->options().min_read_rate_bytes_per_second, 4096U);
    EXPECT_EQ(policy_->options().read_progress_grace_ms, 2500U);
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
          std::string_view("{\"edge_policy.requests_per_second\":\"fast\"}"),
          std::string_view("{\"edge_policy.min_read_rate_bytes_per_second\":-1}"),
          std::string_view("{\"edge_policy.min_read_rate_bytes_per_second\":1000000001}"),
          std::string_view("{\"edge_policy.read_progress_grace_ms\":-1}"),
          std::string_view("{\"edge_policy.read_progress_grace_ms\":3600001}")}) {
        const std::string response = post(body);
        EXPECT_NE(response.find("400"), std::string::npos) << body;
    }
}

}  // namespace
