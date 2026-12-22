// The admin plane with more than one caller: what a role may do, how a refused credential
// differs from a refused request, and how a token is rotated without a restart.
#include "test_socket_compat.hpp"
#include "tinyrpc/http/admin_server.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/audit/audit_log.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"

namespace {

using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::http::AdminIdentity;
using tinyrpc::http::AdminRole;
using tinyrpc::http::AdminServer;
using tinyrpc::http::AdminServerOptions;
using tinyrpc::metrics::Registry;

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
    char chunk[1024];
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
            if (tinyrpc::test::poll(&pending, 1, 1000) <= 0) {
                break;
            }
            continue;
        }
        break;
    }
    return response;
}

class AdminIdentityTest : public ::testing::Test {
protected:
    void SetUp() override {
        AdminServerOptions options;
        options.identities.push_back(AdminIdentity{"reader", {"reader-token"}, AdminRole::Viewer});
        options.identities.push_back(
            AdminIdentity{"writer", {"writer-token"}, AdminRole::Operator});
        options.identities.push_back(AdminIdentity{"oncall", {"oncall-token"}, AdminRole::Admin});
        // One series, so a reader of /metrics gets a body worth asserting on rather than the
        // empty exposition an unused registry renders.
        ASSERT_TRUE(registry_.add_counter("tinyrpc_rpc_requests_total", "requests served", {}, 1)
                        .has_value());
        ASSERT_TRUE(reactor_.open().has_value());
        admin_ = std::make_unique<AdminServer>(reactor_, registry_, options);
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

    std::string get(std::string_view path, std::string_view token) const {
        std::string request = "GET ";
        request += path;
        request += " HTTP/1.0\r\n";
        if (!token.empty()) {
            request += "Authorization: Bearer ";
            request += token;
            request += "\r\n";
        }
        request += "\r\n";
        return http_exchange(admin_->port(), request);
    }

    std::string post(std::string_view path, std::string_view token, std::string_view body) const {
        std::string request = "POST ";
        request += path;
        request += " HTTP/1.0\r\n";
        if (!token.empty()) {
            request += "Authorization: Bearer ";
            request += token;
            request += "\r\n";
        }
        request += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
        request += body;
        return http_exchange(admin_->port(), request);
    }

    DefaultReactor reactor_;
    Registry registry_;
    std::unique_ptr<AdminServer> admin_;
    std::thread loop_;
};

TEST_F(AdminIdentityTest, AViewerReadsButDoesNotWrite) {
    const std::string metrics = get("/metrics", "reader-token");
    EXPECT_NE(metrics.find("200"), std::string::npos) << metrics;
    EXPECT_NE(metrics.find("tinyrpc_rpc"), std::string::npos);

    const std::string config = get("/admin/config", "reader-token");
    EXPECT_NE(config.find("200"), std::string::npos) << config;

    const std::string write = post("/admin/config", "reader-token", R"({"log.level":"debug"})");
    EXPECT_NE(write.find("403"), std::string::npos) << write;
    // A recognised caller asking for too much is not the same answer as an unknown one: the
    // credential is fine, and the body says what would have sufficed.
    EXPECT_EQ(write.find("401"), std::string::npos) << write;
    EXPECT_NE(write.find(R"("role":"viewer")"), std::string::npos) << write;
    EXPECT_NE(write.find(R"("required":"operator")"), std::string::npos) << write;
    EXPECT_EQ(admin_->version(), 0U);
}

TEST_F(AdminIdentityTest, AnOperatorAppliesConfigurationButDoesNotDrain) {
    const std::string applied = post("/admin/config", "writer-token", R"({"log.level":"debug"})");
    EXPECT_NE(applied.find("200"), std::string::npos) << applied;
    EXPECT_EQ(admin_->version(), 1U);

    const std::string drain = post("/admin/drain", "writer-token", "");
    EXPECT_NE(drain.find("403"), std::string::npos) << drain;
    EXPECT_NE(drain.find(R"("required":"admin")"), std::string::npos) << drain;
    EXPECT_FALSE(admin_->drain_requested());
}

TEST_F(AdminIdentityTest, TheOnCallIdentityMayTakeTheInstanceOutOfRotation) {
    const std::string drain = post("/admin/drain", "oncall-token", "");
    EXPECT_NE(drain.find("202"), std::string::npos) << drain;
    EXPECT_TRUE(admin_->drain_requested());
    EXPECT_FALSE(admin_->ready());
}

TEST_F(AdminIdentityTest, AnUnknownTokenAnswers401Everywhere) {
    for (const std::string_view path :
         {"/metrics", "/admin/config", "/admin/status", "/admin/audit"}) {
        const std::string response = get(path, "not-a-token");
        EXPECT_NE(response.find("401"), std::string::npos) << path << ": " << response;
        EXPECT_NE(response.find("WWW-Authenticate: Bearer"), std::string::npos) << path;
    }
    const std::string drain = post("/admin/drain", "not-a-token", "");
    EXPECT_NE(drain.find("401"), std::string::npos) << drain;
    EXPECT_FALSE(admin_->drain_requested());
}

TEST_F(AdminIdentityTest, RotatingATokenKeepsTheOldOneWorkingUntilItIsDropped) {
    std::vector<AdminIdentity> table = admin_->identities();
    ASSERT_EQ(table.size(), 3U);
    // The rotation starts by introducing the new secret next to the old one, so the clients
    // can be moved one at a time instead of all at once.
    table[0].tokens.emplace_back("reader-token-2");
    ASSERT_TRUE(admin_->set_identities(table).has_value());
    EXPECT_NE(get("/metrics", "reader-token").find("200"), std::string::npos);
    EXPECT_NE(get("/metrics", "reader-token-2").find("200"), std::string::npos);

    // ... and ends by dropping the retired one.
    table[0].tokens = {"reader-token-2"};
    ASSERT_TRUE(admin_->set_identities(table).has_value());
    EXPECT_NE(get("/metrics", "reader-token").find("401"), std::string::npos);
    EXPECT_NE(get("/metrics", "reader-token-2").find("200"), std::string::npos);
}

TEST_F(AdminIdentityTest, ATableThatSharesATokenIsRefusedAndTheOldOneKeepsServing) {
    std::vector<AdminIdentity> table = admin_->identities();
    table[1].tokens = {"reader-token"};
    const tinyrpc::Expected<void> refused = admin_->set_identities(table);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::INVALID_ARGUMENT);
    // The refusal changed nothing: the identity that owned the token still answers with it.
    EXPECT_NE(get("/metrics", "reader-token").find("200"), std::string::npos);

    std::vector<AdminIdentity> empty_tokens = admin_->identities();
    empty_tokens[0].tokens.clear();
    EXPECT_FALSE(admin_->set_identities(empty_tokens).has_value());

    std::vector<AdminIdentity> duplicate_name = admin_->identities();
    duplicate_name[1].name = "reader";
    EXPECT_FALSE(admin_->set_identities(duplicate_name).has_value());
}

TEST_F(AdminIdentityTest, TheAuditLineNamesTheIdentityThatActed) {
    auto log = std::make_shared<tinyrpc::audit::RingLog>();
    admin_->attach_audit_log(log);
    const std::string applied = post("/admin/config", "writer-token", R"({"log.level":"debug"})");
    ASSERT_NE(applied.find("200"), std::string::npos) << applied;

    const auto page = log->page(0, 16);
    ASSERT_EQ(page.size(), 1U);
    EXPECT_EQ(page[0].second.caller, "writer");
    EXPECT_EQ(page[0].second.scope, "admin.config");
    // The role is a field of its own rather than a suffix inside `detail`: a reader that has to
    // parse free text to learn the role is a reader that will one day parse it wrong.
    EXPECT_EQ(page[0].second.role, "operator") << page[0].second.detail;
}

TEST_F(AdminIdentityTest, StatusNamesTheIdentitiesAndTheirRoles) {
    const std::string status = get("/admin/status", "reader-token");
    EXPECT_NE(status.find(R"("name":"reader","role":"viewer","tokens":)"), std::string::npos)
        << status;
    EXPECT_NE(status.find(R"("name":"writer","role":"operator","tokens":)"), std::string::npos)
        << status;
    EXPECT_NE(status.find(R"("name":"oncall","role":"admin","tokens":)"), std::string::npos)
        << status;
    // The secrets themselves never appear on the status page.
    EXPECT_EQ(status.find("reader-token"), std::string::npos) << status;
}

TEST(AdminIdentityOptionsTest, ASingleTokenBecomesTheDefaultIdentity) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    Registry registry;
    AdminServerOptions options;
    options.auth_token = "s3cret";
    AdminServer admin(reactor, registry, options);
    ASSERT_TRUE(admin.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    const std::string status = http_exchange(
        admin.port(), "GET /admin/status HTTP/1.0\r\nAuthorization: Bearer s3cret\r\n\r\n");
    EXPECT_NE(status.find(R"("name":"default","role":"admin","tokens":)"), std::string::npos)
        << status;
    const std::string drain = http_exchange(
        admin.port(), "POST /admin/drain HTTP/1.0\r\nAuthorization: Bearer s3cret\r\n\r\n");
    EXPECT_NE(drain.find("202"), std::string::npos) << drain;

    reactor.stop();
    loop.join();
    admin.stop();
}

TEST(AdminIdentityOptionsTest, RefusesASingleTokenNextToATable) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    Registry registry;
    AdminServerOptions options;
    options.auth_token = "s3cret";
    options.identities.push_back(AdminIdentity{"reader", {"reader-token"}, AdminRole::Viewer});
    AdminServer admin(reactor, registry, options);
    const tinyrpc::Expected<void> started = admin.start("127.0.0.1", 0);
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST(AdminIdentityOptionsTest, RefusesATableThatCannotAuthenticateAnyone) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    Registry registry;

    AdminServerOptions nameless;
    nameless.identities.push_back(AdminIdentity{"", {"token"}, AdminRole::Admin});
    AdminServer first(reactor, registry, nameless);
    const tinyrpc::Expected<void> started_nameless = first.start("127.0.0.1", 0);
    ASSERT_FALSE(started_nameless.has_value());
    EXPECT_EQ(started_nameless.error(), ErrorCode::INVALID_ARGUMENT);

    AdminServerOptions secretless;
    secretless.identities.push_back(AdminIdentity{"reader", {}, AdminRole::Viewer});
    AdminServer second(reactor, registry, secretless);
    const tinyrpc::Expected<void> started_secretless = second.start("127.0.0.1", 0);
    ASSERT_FALSE(started_secretless.has_value());
    EXPECT_EQ(started_secretless.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST(AdminIdentityOptionsTest, RefusesARemoteBindWithoutAnyIdentity) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    Registry registry;
    AdminServerOptions options;
    options.allow_remote = true;
    options.allow_plaintext_remote = true;
    AdminServer admin(reactor, registry, options);
    const tinyrpc::Expected<void> started = admin.start("0.0.0.0", 9100);
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error(), ErrorCode::INVALID_ARGUMENT);
}

}  // namespace
