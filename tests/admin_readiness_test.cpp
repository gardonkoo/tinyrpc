// Readiness, and the gate that decides whether the admin plane may be exposed beyond
// loopback. Liveness and readiness answer different questions: a process that answers
// /health but is draining should be taken out of rotation, not restarted, and that is what
// /ready is for.
#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <thread>
#include <utility>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http/admin_server.hpp"
#include "tinyrpc/http/http_client.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"

namespace {

using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::http::AdminServer;
using tinyrpc::http::AdminServerOptions;
using tinyrpc::http::HttpClient;
using tinyrpc::metrics::Registry;

class AdminReadinessTest : public ::testing::Test {
protected:
    void SetUp() override { ASSERT_TRUE(reactor_.open().has_value()); }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        if (admin_ != nullptr) {
            admin_->stop();
        }
    }

    void start(AdminServerOptions options) {
        admin_ = std::make_unique<AdminServer>(reactor_, registry_, std::move(options));
        ASSERT_TRUE(admin_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    DefaultReactor reactor_;
    Registry registry_;
    std::unique_ptr<AdminServer> admin_;
    std::thread loop_;
};

TEST_F(AdminReadinessTest, AnswersReadyWhenNothingSaysOtherwise) {
    start(AdminServerOptions{});
    HttpClient client("127.0.0.1", admin_->port());
    const auto response = client.get("/ready");
    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->status, 200);
    EXPECT_EQ(response->body, "ready");
}

// The whole point: the application decides, and a "no" is a 503 that a supervisor acts on.
TEST_F(AdminReadinessTest, SaysNotReadyWhenTheApplicationSaysSo) {
    AdminServerOptions options;
    options.readiness = [] { return false; };
    start(options);
    EXPECT_FALSE(admin_->ready());

    HttpClient client("127.0.0.1", admin_->port());
    const auto response = client.get("/ready");
    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->status, 503);
    EXPECT_EQ(response->body, "draining");
}

// Wiring readiness to the RPC server's drain flag is the intended deployment, and it has
// to answer both ways: ready while serving, not ready once draining started.
TEST_F(AdminReadinessTest, FollowsAStateTheApplicationPublishes) {
    bool ready = true;
    AdminServerOptions options;
    options.readiness = [&ready] { return ready; };
    start(options);

    HttpClient client("127.0.0.1", admin_->port());
    ASSERT_TRUE(client.get("/ready").has_value());
    ready = false;
    const auto response = client.get("/ready");
    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->status, 503);
}

// Once the plane itself starts draining, even /ready answers 503 -- from the drain gate,
// before the route is reached -- so a probe sees the instance leaving rather than a
// connection that stops answering.
TEST_F(AdminReadinessTest, DrainingThePlaneTakesReadyOutOfRotation) {
    start(AdminServerOptions{});
    admin_->drain(std::chrono::milliseconds(0));
    EXPECT_FALSE(admin_->ready());

    HttpClient client("127.0.0.1", admin_->port());
    const auto response = client.get("/ready");
    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->status, 503);
}

// A remote bind in plaintext would put the bearer token on the wire: refused, and refused
// before any socket is created.
TEST(AdminBindGateTest, RefusesAPlaintextRemoteBind) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    Registry registry;
    AdminServerOptions options;
    options.allow_remote = true;
    options.auth_token = "secret";
    AdminServer admin(reactor, registry, options);
    const Expected<void> started = admin.start("0.0.0.0", 0);
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST(AdminBindGateTest, AcceptsAPlaintextRemoteBindWhenExplicitlyAllowed) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    Registry registry;
    AdminServerOptions options;
    options.allow_remote = true;
    options.allow_plaintext_remote = true;
    options.auth_token = "secret";
    AdminServer admin(reactor, registry, options);
    const Expected<void> started = admin.start("0.0.0.0", 0);
    ASSERT_TRUE(started.has_value()) << tinyrpc::to_string(started.error());
    admin.stop();
}

// A remote bind without any token stays refused: that gate predates this change and must
// not have been loosened by it.
TEST(AdminBindGateTest, StillRequiresATokenForRemote) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    Registry registry;
    AdminServerOptions options;
    options.allow_remote = true;
    options.allow_plaintext_remote = true;
    AdminServer admin(reactor, registry, options);
    const Expected<void> started = admin.start("0.0.0.0", 0);
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error(), ErrorCode::INVALID_ARGUMENT);
}

}  // namespace
