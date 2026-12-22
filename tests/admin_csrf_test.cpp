// A browser is the one client this plane does not serve, and the one a page can aim at it. The
// guard is a function over headers, so most of it is checked without a socket; the rest drives a
// real plane to prove the rules are wired into every mutating route and that a refusal is recorded
// with the identity that made the request.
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
#include "tinyrpc/http/internal/csrf_guard.hpp"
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
using tinyrpc::http::internal::CsrfGuard;
using tinyrpc::http::internal::CsrfRequest;
using tinyrpc::http::internal::CsrfVerdict;
using tinyrpc::metrics::Registry;

CsrfRequest probe(std::string_view method, std::string_view content_type = "",
                  std::string_view origin = "", std::string_view host = "",
                  bool csrf_header = false) {
    CsrfRequest request;
    request.method = method;
    request.content_type = content_type;
    request.origin = origin;
    request.host = host;
    request.csrf_header = csrf_header;
    return request;
}

// What the browser can produce and what it cannot is the whole classifier, so it is checked on its
// own before any of it is trusted inside a server.
TEST(CsrfGuardTest, OnlyTheReadVerbsAreReads) {
    EXPECT_FALSE(CsrfGuard::mutating("GET"));
    EXPECT_FALSE(CsrfGuard::mutating("HEAD"));
    EXPECT_FALSE(CsrfGuard::mutating("OPTIONS"));
    EXPECT_TRUE(CsrfGuard::mutating("POST"));
    EXPECT_TRUE(CsrfGuard::mutating("PUT"));
    EXPECT_TRUE(CsrfGuard::mutating("PATCH"));
    EXPECT_TRUE(CsrfGuard::mutating("DELETE"));
    EXPECT_TRUE(CsrfGuard::mutating("post")) << "the verb is matched the way a client writes it";
    EXPECT_TRUE(CsrfGuard::mutating("TRACE")) << "an unlisted verb is a mutation, not a read";
}

// A form can only submit three encodings, and none of them needs a preflight. They are refused on
// a mutation and ignored on a read: a GET with a form content type changes nothing.
TEST(CsrfGuardTest, AFormEncodingIsRefusedOnAMutation) {
    EXPECT_EQ(CsrfGuard::inspect(probe("POST", "text/plain", "", "", true)),
              CsrfVerdict::simple_form);
    EXPECT_EQ(CsrfGuard::inspect(probe("POST", "application/x-www-form-urlencoded")),
              CsrfVerdict::simple_form);
    EXPECT_EQ(CsrfGuard::inspect(probe("POST", "multipart/form-data; boundary=x")),
              CsrfVerdict::simple_form);
    EXPECT_EQ(CsrfGuard::inspect(probe("POST", "Text/Plain; charset=utf-8")),
              CsrfVerdict::simple_form);
    EXPECT_EQ(CsrfGuard::inspect(probe("POST", "application/json")), CsrfVerdict::clean);
    EXPECT_EQ(CsrfGuard::inspect(probe("POST", "")), CsrfVerdict::clean)
        << "a form always labels its body; an unlabelled one is a client";
    EXPECT_EQ(CsrfGuard::inspect(probe("GET", "text/plain")), CsrfVerdict::clean);
}

// The whole point of the Origin rule: a page cannot lie about it, so a page that says it is
// somewhere else is refused even when it has the secret and the header.
TEST(CsrfGuardTest, AnOriginThatDisagreesWithTheHostIsRefused) {
    EXPECT_EQ(CsrfGuard::inspect(probe("POST", "application/json", "https://evil.example",
                                       "ops.example.com", true)),
              CsrfVerdict::cross_origin);
    EXPECT_EQ(CsrfGuard::inspect(probe("POST", "application/json", "https://ops.example.com:8443",
                                       "ops.example.com:9090", true)),
              CsrfVerdict::cross_origin);
    EXPECT_EQ(
        CsrfGuard::inspect(probe("POST", "application/json", "null", "ops.example.com", true)),
        CsrfVerdict::cross_origin)
        << "an opaque origin names no host, so it cannot agree with one";
    EXPECT_EQ(CsrfGuard::inspect(probe("POST", "application/json", "ops.example.com:1234",
                                       "ops.example.com:1234", true)),
              CsrfVerdict::cross_origin)
        << "an origin without a scheme is not an origin";
}

TEST(CsrfGuardTest, AnOriginThatAgreesWithTheHostIsAccepted) {
    EXPECT_EQ(CsrfGuard::inspect(probe("POST", "application/json", "https://ops.example.com:8443",
                                       "ops.example.com:8443", true)),
              CsrfVerdict::clean);
    EXPECT_EQ(CsrfGuard::inspect(probe("POST", "application/json", "https://ops.example.com",
                                       "ops.example.com", true)),
              CsrfVerdict::clean)
        << "both sides on the scheme's default port";
    EXPECT_EQ(CsrfGuard::inspect(
                  probe("POST", "application/json", "http://[::1]:9000", "[::1]:9000", true)),
              CsrfVerdict::clean)
        << "a bracketed literal is compared as a whole";
    EXPECT_EQ(CsrfGuard::inspect(probe("POST", "application/json", "https://OPS.example.com",
                                       "ops.Example.com", true)),
              CsrfVerdict::clean)
        << "a host is case insensitive";
    EXPECT_EQ(CsrfGuard::inspect(probe("POST", "application/json", "https://ops.example.com/x",
                                       "ops.example.com", true)),
              CsrfVerdict::clean)
        << "the path is not part of the origin";
}

// The header is the second lock: a page that somehow gets its Origin to agree still cannot set a
// header without a preflight, which this plane never answers.
TEST(CsrfGuardTest, BrowserEvidenceWithoutTheHeaderIsRefused) {
    EXPECT_EQ(CsrfGuard::inspect(probe("POST", "application/json", "https://ops.example.com",
                                       "ops.example.com", false)),
              CsrfVerdict::missing_header);
    EXPECT_EQ(
        CsrfGuard::inspect(probe("POST", "", "https://ops.example.com", "ops.example.com", false)),
        CsrfVerdict::missing_header)
        << "a body is not what makes it a browser; the Origin is";
}

// Nothing here has anything to say about a caller that is not a browser: no Origin, no form type.
TEST(CsrfGuardTest, ARequestWithNoOriginIsAClient) {
    EXPECT_EQ(CsrfGuard::inspect(probe("POST", "application/json")), CsrfVerdict::clean);
    EXPECT_EQ(CsrfGuard::inspect(probe("POST", "application/json", "", "ops.example.com", false)),
              CsrfVerdict::clean);
    EXPECT_EQ(CsrfGuard::inspect(probe("DELETE", "")), CsrfVerdict::clean);
}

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

// One identity with the whole role ladder behind it, so a mutation can be driven at each verb the
// plane routes rather than only at the one a viewer may read.
class AdminCsrfTest : public ::testing::Test {
protected:
    void SetUp() override {
        AdminServerOptions options;
        AdminIdentity root;
        root.name = "root";
        root.role = AdminRole::Admin;
        root.tokens.emplace_back("root-token");
        options.identities.push_back(root);
        ASSERT_TRUE(reactor_.open().has_value());
        admin_ = std::make_unique<AdminServer>(reactor_, registry_, options);
        ring_ = std::make_shared<RingLog>(64);
        admin_->attach_audit_log(ring_);
        ASSERT_TRUE(admin_->start("127.0.0.1", 0).has_value());
        port_ = admin_->port();
        host_ = "127.0.0.1:" + std::to_string(port_);
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        admin_->stop();
    }

    // `extra` is the set of headers that makes one request differ from another: Origin, Host, the
    // csrf header and Content-Type are all optional so each rule can be isolated.
    std::string exchange(std::string_view method, std::string_view target, std::string_view body,
                         const std::string& extra) const {
        std::string request(method);
        request += ' ';
        request += target;
        request += " HTTP/1.0\r\nAuthorization: Bearer root-token\r\n";
        request += extra;
        if (!body.empty()) {
            request += "Content-Length: " + std::to_string(body.size()) + "\r\n";
        }
        request += "\r\n";
        request += body;
        return http_exchange(port_, request);
    }

    std::string host_header() const { return "Host: " + host_ + "\r\n"; }

    std::string csrf_header(std::string_view value = "1") const {
        return "X-TinyRPC-Admin: " + std::string(value) + "\r\n";
    }

    static constexpr std::string_view config_body = R"({"log.level":"debug"})";

    DefaultReactor reactor_;
    Registry registry_;
    std::unique_ptr<AdminServer> admin_;
    std::shared_ptr<RingLog> ring_;
    std::uint16_t port_ = 0;
    std::string host_;
    std::thread loop_;
};

// The plane's own clients send no Origin and no form type, and must not notice the guard exists.
TEST_F(AdminCsrfTest, AClientWithNoOriginStillWrites) {
    const std::string response =
        exchange("POST", "/admin/config", config_body, "Content-Type: application/json\r\n");
    EXPECT_NE(response.find("200"), std::string::npos) << response;
    EXPECT_EQ(admin_->csrf_rejected_count(), 0U);
}

// The form encoding is refused before the handler runs: a cross-site post cannot change anything
// even if it manages to carry a credential.
TEST_F(AdminCsrfTest, AFormPostIsRefusedBeforeTheHandler) {
    const std::string response = exchange(
        "POST", "/admin/config", config_body,
        "Content-Type: text/plain\r\n" + host_header() + "Origin: https://evil.example\r\n");
    EXPECT_NE(response.find("415"), std::string::npos) << response;
    EXPECT_NE(response.find("application/json"), std::string::npos) << "the fix is not named";
    EXPECT_EQ(admin_->csrf_rejected_count(), 1U);
    const std::string config = exchange("GET", "/admin/config", "", "");
    EXPECT_EQ(config.find("debug"), std::string::npos) << "the refused body was applied";
}

// An Origin that names another host is a page, and a page is not an operator.
TEST_F(AdminCsrfTest, AnOriginThatIsNotTheHostIsRefused) {
    const std::string response =
        exchange("POST", "/admin/drain", "",
                 host_header() + "Origin: https://evil.example\r\n" + csrf_header());
    EXPECT_NE(response.find("403"), std::string::npos) << response;
    EXPECT_NE(response.find("cross_origin"), std::string::npos) << response;
}

// A same-origin page still cannot set a header without a preflight the plane never answers, and
// the refusal names the header so a client that is meant to work can be fixed from the answer.
TEST_F(AdminCsrfTest, ABrowserWithoutTheHeaderIsRefused) {
    const std::string response =
        exchange("POST", "/admin/drain", "", host_header() + "Origin: http://" + host_ + "\r\n");
    EXPECT_NE(response.find("403"), std::string::npos) << response;
    EXPECT_NE(response.find("missing_csrf_header"), std::string::npos) << response;
    EXPECT_NE(response.find(std::string(tinyrpc::ADMIN_CSRF_HEADER)), std::string::npos)
        << response;
}

// With both locks satisfied the request is served: the guard is a shape check, not a ban on
// browsers, and a browser front end with the header is a supported client.
TEST_F(AdminCsrfTest, ABrowserWithTheHeaderIsServed) {
    const std::string response =
        exchange("POST", "/admin/drain", "",
                 host_header() + "Origin: http://" + host_ + "\r\n" + csrf_header());
    // 202 is the answer `/admin/drain` gives when it accepts: refused requests never reach it.
    EXPECT_NE(response.find("202"), std::string::npos) << response;
    EXPECT_NE(response.find("draining"), std::string::npos) << response;
    EXPECT_EQ(admin_->csrf_rejected_count(), 0U);
}

// The refusal is written down with the identity that made it: an operator's own browser talking to
// the wrong host is the incident, not an anonymous scanner.
TEST_F(AdminCsrfTest, ARefusalIsRecordedWithTheIdentity) {
    (void)exchange("POST", "/admin/drain", "", host_header() + "Origin: https://evil.example\r\n");
    const auto page = ring_->page(0, 8);
    const Record* refusal = nullptr;
    for (const auto& entry : page) {
        if (entry.second.scope == "admin.csrf") {
            refusal = &entry.second;
        }
    }
    ASSERT_NE(refusal, nullptr) << "a refused mutation left no record";
    EXPECT_EQ(refusal->caller, "root");
    EXPECT_EQ(refusal->role, "admin");
    EXPECT_EQ(refusal->token_id, "");
    EXPECT_EQ(refusal->outcome, ErrorCode::PERMISSION_DENIED);
    EXPECT_NE(refusal->detail.find("Origin"), std::string::npos) << refusal->detail;
}

// Authentication comes first, so a stranger's cross-site post is still answered 401: the guard must
// not become a way to learn whether a request was otherwise acceptable.
TEST_F(AdminCsrfTest, AnUnauthenticatedCrossSitePostIsStill401) {
    std::string request = "POST /admin/drain HTTP/1.0\r\n";
    request += host_header();
    request += "Origin: https://evil.example\r\n";
    request += "Content-Type: text/plain\r\n";
    request += "Content-Length: 0\r\n\r\n";
    const std::string response = http_exchange(port_, request);
    EXPECT_NE(response.find("401"), std::string::npos) << response;
    EXPECT_EQ(admin_->csrf_rejected_count(), 0U);
    EXPECT_EQ(admin_->auth_failure_count(), 1U);
}

// A read changes nothing, so a page that reads is the operator's own browser doing its job.
TEST_F(AdminCsrfTest, AReadIgnoresTheOrigin) {
    const std::string response =
        exchange("GET", "/admin/status", "", host_header() + "Origin: https://evil.example\r\n");
    EXPECT_NE(response.find("200"), std::string::npos) << response;
    EXPECT_EQ(admin_->csrf_rejected_count(), 0U);
}

}  // namespace
