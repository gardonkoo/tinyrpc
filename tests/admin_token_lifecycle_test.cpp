// The credential's lifecycle: which key was used, whether it is inside its window, and what a
// rotation leaves behind in the log. A secret alone cannot answer any of those three.
#include "test_socket_compat.hpp"
#include "tinyrpc/http/admin_server.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <chrono>  // IWYU pragma: keep
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/audit/audit_log.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"

namespace {

using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::audit::Record;
using tinyrpc::audit::RingLog;
using tinyrpc::http::AdminIdentity;
using tinyrpc::http::AdminRole;
using tinyrpc::http::AdminServer;
using tinyrpc::http::AdminServerOptions;
using tinyrpc::http::AdminToken;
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

std::int64_t wall_seconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

AdminToken token_with(std::string id, std::string secret, std::int64_t not_before,
                      std::int64_t expires_at) {
    AdminToken token;
    token.id = std::move(id);
    token.secret = std::move(secret);
    token.not_before = not_before;
    token.expires_at = expires_at;
    return token;
}

class AdminTokenLifecycleTest : public ::testing::Test {
protected:
    void SetUp() override {
        AdminServerOptions options;
        AdminIdentity writer;
        writer.name = "writer";
        writer.role = AdminRole::Operator;
        writer.tokens.push_back(token_with("k1", "writer-k1", 0, 0));
        options.identities.push_back(writer);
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

    // Replaces the table with one identity whose single token carries the given window.
    void install_window(std::int64_t not_before, std::int64_t expires_at) {
        AdminIdentity identity;
        identity.name = "writer";
        identity.role = AdminRole::Operator;
        identity.tokens.push_back(token_with("k1", "writer-k1", not_before, expires_at));
        ASSERT_TRUE(admin_->set_identities({identity}).has_value());
    }

    DefaultReactor reactor_;
    Registry registry_;
    std::unique_ptr<AdminServer> admin_;
    std::shared_ptr<RingLog> ring_;
    std::uint16_t port_ = 0;
    std::thread loop_;
};

// A read is not audited -- only mutations and refusals are -- so the id is asserted on the line a
// change writes, which is the one an operator reads back.
TEST_F(AdminTokenLifecycleTest, AChangeRecordsTheTokenIdThatMadeIt) {
    std::string request = "POST /admin/config HTTP/1.0\r\nAuthorization: Bearer writer-k1\r\n";
    const std::string body = R"({"log.level":"debug"})";
    request += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
    request += body;
    ASSERT_NE(http_exchange(port_, request).find("200"), std::string::npos);
    const auto page = ring_->page(0, 8);
    ASSERT_EQ(page.size(), 1U);
    EXPECT_EQ(page[0].second.caller, "writer");
    EXPECT_EQ(page[0].second.token_id, "k1") << page[0].second.detail;
}

// A secret with no window is a secret with no window: the implicit construction keeps every
// existing table working, and nothing about it is treated as expired.
TEST_F(AdminTokenLifecycleTest, ATokenWithoutAWindowAuthenticates) {
    EXPECT_NE(get("/admin/status", "writer-k1").find("200"), std::string::npos);
    EXPECT_EQ(admin_->auth_expired_count(), 0U);
}

// The window is enforced against the wall clock, and the answer is the same 401 a wrong secret
// gets -- a client learns nothing about whether the token exists.
TEST_F(AdminTokenLifecycleTest, AnExpiredTokenAnswers401) {
    install_window(0, wall_seconds() - 1);
    const std::string response = get("/admin/status", "writer-k1");
    EXPECT_NE(response.find("401"), std::string::npos) << response;
    EXPECT_EQ(response.find("expired"), std::string::npos) << "the answer named the reason";
    EXPECT_EQ(admin_->auth_expired_count(), 1U);
}

TEST_F(AdminTokenLifecycleTest, ATokenThatHasNotStartedAnswers401) {
    install_window(wall_seconds() + 3600, 0);
    EXPECT_NE(get("/admin/status", "writer-k1").find("401"), std::string::npos);
    EXPECT_EQ(admin_->auth_expired_count(), 1U);
}

// The record of an expired attempt names who it was and which key, because the secret matched:
// during a rotation this is the line that says a client is still on the key being retired.
TEST_F(AdminTokenLifecycleTest, AnExpiredTokenIsRecordedByNameAndKey) {
    install_window(0, wall_seconds() - 1);
    (void)get("/admin/status", "writer-k1");
    // Two lines: the rotation that installed the window, and the refusal. The refusal is the one
    // this test is about; it is picked by outcome rather than by position so the page order is not
    // part of the assertion.
    const Record* refusal = nullptr;
    const auto page = ring_->page(0, 8);
    for (const auto& entry : page) {
        if (entry.second.outcome == ErrorCode::UNAUTHENTICATED) {
            ASSERT_EQ(refusal, nullptr) << "one expired attempt wrote two refusals";
            refusal = &entry.second;
        }
    }
    ASSERT_NE(refusal, nullptr) << "an expired attempt left no record";
    const Record& record = *refusal;
    EXPECT_EQ(record.caller, "writer") << "an expired key is not an anonymous guess";
    EXPECT_EQ(record.role, "operator");
    EXPECT_EQ(record.token_id, "k1");
    EXPECT_EQ(record.outcome, ErrorCode::UNAUTHENTICATED);
    EXPECT_NE(record.detail.find("token expired at"), std::string::npos) << record.detail;
}

// An expired key is not a guess, so it does not spend the guess budget: a deployment that missed
// a rotation must not be able to lock out everyone sharing its address.
TEST_F(AdminTokenLifecycleTest, AnExpiredKeyDoesNotSpendTheGuessBudget) {
    install_window(0, wall_seconds() - 1);
    const int burst = static_cast<int>(tinyrpc::ADMIN_AUTH_SOURCE_FAILURE_BURST);
    for (int index = 0; index < burst * 4; ++index) {
        ASSERT_NE(get("/admin/status", "writer-k1").find("401"), std::string::npos)
            << "attempt " << index;
    }
    EXPECT_EQ(admin_->auth_throttled_count(), 0U) << "a stale client was treated as a guesser";
    EXPECT_EQ(admin_->auth_failure_count(), 0U);
    // A window that is valid again admits the same client immediately.
    install_window(0, 0);
    EXPECT_NE(get("/admin/status", "writer-k1").find("200"), std::string::npos);
}

// A rotation is audited even though no request caused it: it is the moment a secret gains or
// loses authority, and the line says which keys changed rather than that "something changed".
TEST_F(AdminTokenLifecycleTest, AddingAndDroppingAKeyIsAuditedAsADiff) {
    AdminIdentity identity;
    identity.name = "writer";
    identity.role = AdminRole::Operator;
    identity.tokens.push_back(token_with("k1", "writer-k1", 0, 0));
    identity.tokens.push_back(token_with("k2", "writer-k2", 0, 0));
    ASSERT_TRUE(admin_->set_identities({identity}).has_value());

    auto page = ring_->page(0, 8);
    ASSERT_EQ(page.size(), 1U);
    EXPECT_EQ(page[0].second.method, "set_identities");
    EXPECT_EQ(page[0].second.caller, "process") << "a rotation has no bearer to name";
    EXPECT_EQ(page[0].second.outcome, ErrorCode::OK);
    EXPECT_NE(page[0].second.detail.find("tokens.added=writer/k2"), std::string::npos)
        << page[0].second.detail;

    identity.tokens.erase(identity.tokens.begin());
    ASSERT_TRUE(admin_->set_identities({identity}).has_value());
    page = ring_->page(0, 8);
    ASSERT_EQ(page.size(), 2U);
    EXPECT_NE(page[1].second.detail.find("tokens.removed=writer/k1"), std::string::npos)
        << page[1].second.detail;
}

// A refused rotation changes nothing, and the refusal is on the record too: an operator who
// thinks they rotated and did not needs to see that in the log, not in an exception they missed.
TEST_F(AdminTokenLifecycleTest, ARefusedRotationIsAuditedAndLeavesTheTableServing) {
    AdminIdentity identity;
    identity.name = "writer";
    identity.role = AdminRole::Operator;
    identity.tokens.push_back(token_with("k1", "writer-k1", 0, 0));
    identity.tokens.push_back(token_with("k1", "writer-k2", 0, 0));
    const auto refused = admin_->set_identities({identity});
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::INVALID_ARGUMENT);

    const auto page = ring_->page(0, 8);
    ASSERT_EQ(page.size(), 1U);
    EXPECT_EQ(page[0].second.outcome, ErrorCode::INVALID_ARGUMENT);
    EXPECT_NE(page[0].second.detail.find("refused=INVALID_ARGUMENT"), std::string::npos)
        << page[0].second.detail;
    EXPECT_NE(get("/admin/status", "writer-k1").find("200"), std::string::npos)
        << "a refused rotation took the working key with it";
}

// A window that ends before it starts is a typo, and it is refused at the door rather than served
// as "always expired" -- the second is indistinguishable from a broken secret at runtime.
TEST_F(AdminTokenLifecycleTest, AWindowThatEndsBeforeItStartsIsRefused) {
    AdminIdentity identity;
    identity.name = "writer";
    identity.role = AdminRole::Operator;
    identity.tokens.push_back(token_with("k1", "writer-k1", 2000, 1000));
    const auto refused = admin_->set_identities({identity});
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST_F(AdminTokenLifecycleTest, ASecondKeyWithTheSameIdIsRefused) {
    AdminIdentity identity;
    identity.name = "writer";
    identity.role = AdminRole::Operator;
    identity.tokens.push_back(token_with("k1", "writer-k1", 0, 0));
    identity.tokens.push_back(token_with("k1", "writer-k2", 0, 0));
    EXPECT_FALSE(admin_->set_identities({identity}).has_value());

    identity.tokens[1].id = "k2";
    EXPECT_TRUE(admin_->set_identities({identity}).has_value());
}

// The status page answers "which keys are live, and until when" without ever putting a secret on
// the wire: ids and windows only.
TEST_F(AdminTokenLifecycleTest, StatusListsTheKeysAndTheirWindowsButNoSecrets) {
    install_window(0, 1'900'000'000);
    const std::string status = get("/admin/status", "writer-k1");
    EXPECT_NE(status.find(R"({"id":"k1","not_before":0,"expires_at":1900000000})"),
              std::string::npos)
        << status;
    EXPECT_EQ(status.find("writer-k1"), std::string::npos) << "a secret reached the status page";
}

}  // namespace
