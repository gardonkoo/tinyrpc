// What an admin audit line is made of after this commit: who acted and in which role, which
// token, from which address, under which config version -- and the fact that a refused credential
// is recorded too, once per refusal episode rather than once per guess.
#include "test_socket_compat.hpp"
#include "tinyrpc/http/admin_server.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

#include <gtest/gtest.h>

#include "tinyrpc/audit/audit_log.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"

namespace {

using tinyrpc::DefaultReactor;
using tinyrpc::audit::Record;
using tinyrpc::audit::RingLog;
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

// The JSON line shape every sink and the endpoint share. Checked directly rather than through the
// endpoint so a missing field names itself.
TEST(AdminAuditRecordTest, TheLineCarriesRoleTokenPeerAndVersion) {
    Record record;
    record.service = "admin";
    record.method = "POST /admin/config";
    record.caller = "writer";
    record.role = "operator";
    record.token_id = "tok-2";
    record.peer = "10.0.0.7";
    record.config_version = "4";
    record.scope = "admin.config";
    record.detail = "x";
    record.outcome = tinyrpc::ErrorCode::OK;

    const std::string line = tinyrpc::audit::to_json(1, record);
    EXPECT_NE(line.find(R"("caller":"writer")"), std::string::npos) << line;
    EXPECT_NE(line.find(R"("role":"operator")"), std::string::npos) << line;
    EXPECT_NE(line.find(R"("token_id":"tok-2")"), std::string::npos) << line;
    EXPECT_NE(line.find(R"("peer":"10.0.0.7")"), std::string::npos) << line;
    EXPECT_NE(line.find(R"("config_version":"4")"), std::string::npos) << line;
}

class AdminAuditRecordTestServer : public ::testing::Test {
protected:
    void SetUp() override {
        AdminServerOptions options;
        options.identities.push_back(AdminIdentity{"reader", {"reader-token"}, AdminRole::Viewer});
        options.identities.push_back(
            AdminIdentity{"writer", {"writer-token"}, AdminRole::Operator});
        ASSERT_TRUE(reactor_.open().has_value());
        admin_ = std::make_unique<AdminServer>(reactor_, registry_, options);
        ring_ = std::make_shared<RingLog>(64);
        admin_->attach_audit_log(ring_);
        ASSERT_TRUE(admin_->start("127.0.0.1", 0).has_value());
        port_ = admin_->port();
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        admin_->stop();
    }

    std::string post(std::string_view target, std::string_view token, std::string_view body) const {
        std::string request = "POST ";
        request += target;
        request += " HTTP/1.0\r\nAuthorization: Bearer ";
        request += token;
        request += "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n";
        request += body;
        return http_exchange(port_, request);
    }

    std::string get(std::string_view target, std::string_view token) const {
        std::string request = "GET ";
        request += target;
        request += " HTTP/1.0\r\n";
        if (!token.empty()) {
            request += "Authorization: Bearer ";
            request += token;
            request += "\r\n";
        }
        request += "\r\n";
        return http_exchange(port_, request);
    }

    DefaultReactor reactor_;
    Registry registry_;
    std::unique_ptr<AdminServer> admin_;
    std::shared_ptr<RingLog> ring_;
    std::uint16_t port_ = 0;
    std::thread loop_;
};

// A change leaves one record that answers "who, in which role, from where, under which version"
// without the reader having to correlate anything.
TEST_F(AdminAuditRecordTestServer, AChangeRecordsWhoActedInWhichRoleFromWhere) {
    ASSERT_NE(post("/admin/config", "writer-token", R"({"log.level":"debug"})").find("200"),
              std::string::npos);
    const auto page = ring_->page(0, 8);
    ASSERT_EQ(page.size(), 1U);
    const Record& record = page[0].second;
    EXPECT_EQ(record.caller, "writer");
    EXPECT_EQ(record.role, "operator");
    EXPECT_EQ(record.peer, "127.0.0.1") << "the request's source address never reached the line";
    EXPECT_EQ(record.config_version, "1") << record.config_version;
    EXPECT_EQ(record.outcome, tinyrpc::ErrorCode::OK);
    EXPECT_TRUE(record.token_id.empty()) << "tokens do not carry ids yet";
}

// A valid credential aimed at a verb it does not cover is a recorded event, not a silent 403.
TEST_F(AdminAuditRecordTestServer, ARefusedVerbIsRecordedWithTheRoleThatFellShort) {
    ASSERT_NE(post("/admin/config", "reader-token", R"({"log.level":"debug"})").find("403"),
              std::string::npos);
    const auto page = ring_->page(0, 8);
    ASSERT_EQ(page.size(), 1U);
    const Record& record = page[0].second;
    EXPECT_EQ(record.caller, "reader");
    EXPECT_EQ(record.role, "viewer");
    EXPECT_EQ(record.peer, "127.0.0.1");
    EXPECT_EQ(record.outcome, tinyrpc::ErrorCode::PERMISSION_DENIED);
    EXPECT_NE(record.detail.find("required=operator"), std::string::npos) << record.detail;
}

// A wrong credential is recorded, the record names nobody, and the version is the one in force.
TEST_F(AdminAuditRecordTestServer, AWrongCredentialIsRecordedWithoutNamingAnyone) {
    ASSERT_NE(get("/admin/status", "wrong-token").find("401"), std::string::npos);
    const auto page = ring_->page(0, 8);
    ASSERT_EQ(page.size(), 1U);
    const Record& record = page[0].second;
    EXPECT_EQ(record.caller, "anonymous");
    EXPECT_TRUE(record.role.empty()) << "a role was invented for a caller that never authenticated";
    EXPECT_EQ(record.method, "GET /admin/status");
    EXPECT_EQ(record.peer, "127.0.0.1");
    EXPECT_EQ(record.outcome, tinyrpc::ErrorCode::UNAUTHENTICATED);
}

// The bound that keeps the ring usable under a flood: every 401 during the burst is recorded, the
// transition into 429 is recorded, and the rest of the refusals are counted rather than written.
TEST_F(AdminAuditRecordTestServer, AFloodOfGuessesStopsBeingWrittenOnceTheSourceIsCutOff) {
    const int burst = static_cast<int>(tinyrpc::ADMIN_AUTH_SOURCE_FAILURE_BURST);
    int refusals = 0;
    for (int index = 0; index < burst + 5; ++index) {
        const std::string response = get("/admin/status", "wrong-token");
        if (response.find("429") != std::string::npos) {
            ++refusals;
        }
    }
    ASSERT_GT(refusals, 0) << "the source was never cut off";
    ASSERT_GT(admin_->auth_throttled_count(), 1U) << "only the announced refusal happened";

    const auto page = ring_->page(0, 64);
    EXPECT_EQ(page.size(), static_cast<std::size_t>(burst) + 1U)
        << "one line per allowed guess plus the first refusal, and nothing per refused guess";
    bool saw_refusal = false;
    for (const auto& entry : page) {
        if (entry.second.outcome == tinyrpc::ErrorCode::RESOURCE_EXHAUSTED) {
            saw_refusal = true;
            EXPECT_EQ(entry.second.caller, "anonymous");
        }
    }
    EXPECT_TRUE(saw_refusal) << "the transition into refusal was never recorded";
}

}  // namespace
