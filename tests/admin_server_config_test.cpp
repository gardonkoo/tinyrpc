// The admin config endpoint: every allowlisted key at both ends of its range,
// the rejections an operator triggers by hand, and the bearer token gate.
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
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"

namespace {

using tinyrpc::DefaultReactor;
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

class AdminConfigTest : public ::testing::Test {
protected:
    void SetUp() override {
        AdminServerOptions options;
        options.auth_token = "s3cret";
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

    std::string post(std::string_view body,
                     std::string_view authorization = "Bearer s3cret") const {
        std::string request = "POST /admin/config HTTP/1.0\r\n";
        if (!authorization.empty()) {
            request += "Authorization: ";
            request += authorization;
            request += "\r\n";
        }
        request += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
        request += body;
        return http_exchange(admin_->port(), request);
    }

    std::string get_config() const {
        return http_exchange(admin_->port(),
                             "GET /admin/config HTTP/1.0\r\nAuthorization: Bearer s3cret\r\n\r\n");
    }

    DefaultReactor reactor_;
    Registry registry_;
    std::unique_ptr<AdminServer> admin_;
    std::thread loop_;
};

TEST_F(AdminConfigTest, RejectsTheWrongAuthorizationScheme) {
    const std::string response = post("{\"log.level\":\"debug\"}", "Basic s3cret");
    EXPECT_NE(response.find("401"), std::string::npos);
    EXPECT_NE(response.find("WWW-Authenticate: Bearer"), std::string::npos);
}

TEST_F(AdminConfigTest, RejectsAMissingAuthorizationHeader) {
    const std::string response = post("{\"log.level\":\"debug\"}", "");
    EXPECT_NE(response.find("401"), std::string::npos);
}

TEST_F(AdminConfigTest, RejectsABodyThatIsNotAJsonObject) {
    for (const std::string_view body : {"[]", "3", "not json"}) {
        const std::string response = post(body);
        EXPECT_NE(response.find("400"), std::string::npos) << body;
        EXPECT_NE(response.find("invalid json object"), std::string::npos) << body;
    }
}

TEST_F(AdminConfigTest, EscapesAnUnknownKeyThatCarriesControlCharacters) {
    // The key never matches the allowlist, and echoing it back has to escape the
    // quote, backslash, newline, carriage return and tab it contains.
    const std::string body = "{\"we\\\"ird\\\\k\\n\\r\\tey\": 1}";
    const std::string response = post(body);
    EXPECT_NE(response.find("400"), std::string::npos);
    EXPECT_NE(response.find("unknown key: we\\\"ird\\\\k\\n\\r\\tey"), std::string::npos);
}

TEST_F(AdminConfigTest, EscapesTheControlBytesWithNoShortForm) {
    // 0x08 and 0x1f have no short escape, and this reply used to carry them raw: the body was
    // then not a document any parser would read. They are numeric escapes now, and nothing raw
    // leaves this server.
    const std::string body = "{\"we\\u0008ird\\u001fkey\": 1}";
    const std::string response = post(body);
    EXPECT_NE(response.find("400"), std::string::npos);
    EXPECT_NE(response.find("we\\u0008ird\\u001fkey"), std::string::npos);
    EXPECT_EQ(response.find('\b'), std::string::npos);
    EXPECT_EQ(response.find('\x1f'), std::string::npos);
}

TEST_F(AdminConfigTest, RejectsAKeyThatIsNotUtf8) {
    // The parser refuses the body before the allowlist sees it, so a key that is not text cannot
    // be echoed, stored or compared.
    const std::string body = "{\"bad\x80key\": 1}";
    const std::string response = post(body);
    EXPECT_NE(response.find("400"), std::string::npos);
    EXPECT_NE(response.find("invalid json object"), std::string::npos);
}

TEST_F(AdminConfigTest, RejectsAReadOnlyKey) {
    const std::string response = post("{\"server.listen_port\": 8080}");
    EXPECT_NE(response.find("400"), std::string::npos);
    EXPECT_NE(response.find("read only key"), std::string::npos);
}

TEST_F(AdminConfigTest, RejectsATypeMismatchOnTheLogLevel) {
    const std::string response = post("{\"log.level\": 5}");
    EXPECT_NE(response.find("400"), std::string::npos);
    EXPECT_NE(response.find("invalid value for log.level"), std::string::npos);
}

TEST_F(AdminConfigTest, RejectsAThresholdOutsideItsRange) {
    for (const std::string_view body :
         {std::string_view("{\"circuit_breaker.failure_threshold\": 0}"),
          std::string_view("{\"circuit_breaker.failure_threshold\": 100001}"),
          std::string_view("{\"load_balancer.failure_threshold\": 0}"),
          std::string_view("{\"circuit_breaker.open_window_ms\": 0}"),
          std::string_view("{\"circuit_breaker.open_window_ms\": 3600001}"),
          std::string_view("{\"load_balancer.isolation_window_ms\": 3600001}")}) {
        const std::string response = post(body);
        EXPECT_NE(response.find("400"), std::string::npos) << body;
    }
}

TEST_F(AdminConfigTest, RejectsANonNumericThreshold) {
    for (const std::string_view body :
         {std::string_view("{\"circuit_breaker.failure_threshold\": \"many\"}"),
          std::string_view("{\"circuit_breaker.open_window_ms\": \"soon\"}"),
          std::string_view("{\"rate_limiter.rate_per_second\": \"fast\"}"),
          std::string_view("{\"rate_limiter.burst\": \"lots\"}")}) {
        const std::string response = post(body);
        EXPECT_NE(response.find("400"), std::string::npos) << body;
    }
}

TEST_F(AdminConfigTest, RejectsARateLimiterOutsideItsRange) {
    for (const std::string_view body : {std::string_view("{\"rate_limiter.rate_per_second\": 0}"),
                                        std::string_view("{\"rate_limiter.burst\": 0.5}"),
                                        std::string_view("{\"rate_limiter.burst\": 0}")}) {
        const std::string response = post(body);
        EXPECT_NE(response.find("400"), std::string::npos) << body;
    }
}

TEST_F(AdminConfigTest, RejectsAnIdentityQuotaOutsideItsRange) {
    for (const std::string_view body :
         {std::string_view("{\"rate_limiter.identity_rate_per_second\": 0}"),
          std::string_view("{\"rate_limiter.identity_burst\": 0}"),
          std::string_view("{\"rate_limiter.identity_max_keys\": 0}"),
          std::string_view("{\"rate_limiter.identity_max_keys\": 65537}"),
          std::string_view("{\"rate_limiter.identity_rate_per_second\": \"fast\"}")}) {
        const std::string response = post(body);
        EXPECT_NE(response.find("400"), std::string::npos) << body;
    }
}

TEST_F(AdminConfigTest, AppliesTheIdentityQuota) {
    const std::string response = post(
        "{\"rate_limiter.identity_rate_per_second\":12.5,"
        "\"rate_limiter.identity_burst\":25,\"rate_limiter.identity_max_keys\":128}");
    EXPECT_NE(response.find("200"), std::string::npos);
    EXPECT_NE(response.find("\"applied\":3"), std::string::npos);

    const std::string rendered = get_config();
    EXPECT_NE(rendered.find("\"rate_limiter.identity_rate_per_second\":12.500000"),
              std::string::npos);
    EXPECT_NE(rendered.find("\"rate_limiter.identity_burst\":25"), std::string::npos);
    EXPECT_NE(rendered.find("\"rate_limiter.identity_max_keys\":128"), std::string::npos);
}

TEST_F(AdminConfigTest, AppliesEveryAllowedKindAndRendersIt) {
    const std::string response = post(
        "{\"log.level\":\"debug\",\"circuit_breaker.failure_threshold\":5,"
        "\"rate_limiter.rate_per_second\":2.5,\"rate_limiter.burst\":3}");
    EXPECT_NE(response.find("200"), std::string::npos);
    EXPECT_NE(response.find("\"applied\":4"), std::string::npos);

    const std::string rendered = get_config();
    EXPECT_NE(rendered.find("\"log.level\":\"debug\""), std::string::npos);
    EXPECT_NE(rendered.find("\"circuit_breaker.failure_threshold\":5"), std::string::npos);
    // Doubles are stored through std::to_string, so the fraction is padded.
    EXPECT_NE(rendered.find("\"rate_limiter.rate_per_second\":2.500000"), std::string::npos);
    // A JSON integer stays an integer, so burst renders without a fraction.
    EXPECT_NE(rendered.find("\"rate_limiter.burst\":3"), std::string::npos);
}

TEST_F(AdminConfigTest, CountsEachAttemptByOutcomeAndPublishesTheVersion) {
    // The two things an operator watching a scrape needs: how many attempts the plane saw, and
    // which one of them moved the version. An apply and a refusal must not look alike there.
    const std::string applied = post("{\"log.level\":\"debug\"}");
    ASSERT_NE(applied.find("200"), std::string::npos) << applied;
    const std::string invalid = post("{\"not.a.key\":1}");
    ASSERT_NE(invalid.find("400"), std::string::npos) << invalid;

    const std::string metrics = http_exchange(
        admin_->port(), "GET /metrics HTTP/1.0\r\nAuthorization: Bearer s3cret\r\n\r\n");
    EXPECT_NE(metrics.find("tinyrpc_admin_config_apply_total{outcome=\"applied\"} 1"),
              std::string::npos)
        << metrics;
    EXPECT_NE(metrics.find("tinyrpc_admin_config_apply_total{outcome=\"invalid\"} 1"),
              std::string::npos)
        << metrics;
    EXPECT_EQ(metrics.find("outcome=\"refused\""), std::string::npos) << metrics;
    // One apply ran, so the adopted version is 1 and the refusal did not touch it.
    EXPECT_NE(metrics.find("tinyrpc_admin_config_version 1"), std::string::npos) << metrics;
}

TEST_F(AdminConfigTest, AnInvalidAttemptIsAuditedEvenThoughNothingWasWritten) {
    // "Nothing happened" is exactly the case where an empty audit log looks like a request
    // that never arrived, so the 400 leaves a trace naming the key the operator typed.
    std::vector<tinyrpc::audit::Record> records;
    admin_->set_audit_sink(
        [&records](const tinyrpc::audit::Record& record) { records.push_back(record); });

    ASSERT_NE(post("{\"not.a.key\":1}").find("400"), std::string::npos);

    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records[0].scope, "admin.config");
    EXPECT_NE(records[0].detail.find("invalid="), std::string::npos) << records[0].detail;
    EXPECT_NE(records[0].detail.find("not.a.key"), std::string::npos) << records[0].detail;
    EXPECT_EQ(records[0].outcome, tinyrpc::ErrorCode::INVALID_ARGUMENT);
}

}  // namespace
