// The admin plane's half of E2 and E4: the audit page an operator reads, the before/after
// a configuration change leaves in it, and the components that adopt the change while the
// process is running.
#include "test_socket_compat.hpp"
#include "tinyrpc/http/admin_server.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

#include <gtest/gtest.h>

#include "tinyrpc/audit/audit_log.hpp"
#include "tinyrpc/governance/circuit_breaker.hpp"
#include "tinyrpc/governance/internal/config_apply.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"

namespace {

using tinyrpc::DefaultReactor;
using tinyrpc::audit::Record;
using tinyrpc::audit::RingLog;
using tinyrpc::governance::CircuitBreaker;
using tinyrpc::governance::ConfigApplier;
using ::tinyrpc::governance::internal::attach_circuit_breaker;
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

class AuditAdminTest : public ::testing::Test {
protected:
    void SetUp() override {
        AdminServerOptions options;
        options.auth_token = "s3cret";
        ASSERT_TRUE(reactor_.open().has_value());
        admin_ = std::make_unique<AdminServer>(reactor_, registry_, options);
        ring_ = std::make_shared<RingLog>(64);
        // Attached per test rather than here: one of the cases is what the endpoint says
        // when nothing is attached, and a second server on this reactor would mean stopping
        // one while the loop is still dispatching -- which TSan rightly calls a race.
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
        return http_exchange(admin_->port(), request);
    }

    std::string get(std::string_view target) const {
        std::string request = "GET ";
        request += target;
        request += " HTTP/1.0\r\nAuthorization: Bearer s3cret\r\n\r\n";
        return http_exchange(admin_->port(), request);
    }

    DefaultReactor reactor_;
    Registry registry_;
    std::unique_ptr<AdminServer> admin_;
    std::shared_ptr<RingLog> ring_;
    std::thread loop_;
};

// An empty page and a missing log are different answers; an operator should not have to
// guess which one they got.
TEST_F(AuditAdminTest, SaysSoWhenNoAuditLogIsAttached) {
    // Nothing attached here: the fixture leaves the log off and each case that wants one
    // attaches it, so no second server has to be started on a reactor already dispatching.
    const std::string response = get("/admin/audit");
    EXPECT_NE(response.find("404"), std::string::npos);
    EXPECT_NE(response.find("audit log not attached"), std::string::npos);
}

TEST_F(AuditAdminTest, PagesTheLogThroughTheEndpoint) {
    admin_->attach_audit_log(ring_);
    Record first;
    first.service = "Echo";
    first.method = "One";
    first.caller = "svc-a";
    ring_->append(first);
    Record second = first;
    second.method = "Two";
    ring_->append(second);
    Record third = first;
    third.method = "Three";
    ring_->append(third);

    const std::string response = get("/admin/audit?after=0&limit=2");
    EXPECT_NE(response.find("\"seq\":1"), std::string::npos);
    EXPECT_NE(response.find("\"seq\":2"), std::string::npos);
    EXPECT_EQ(response.find("\"seq\":3"), std::string::npos);
    EXPECT_NE(response.find("\"next\":2"), std::string::npos);
}

// What E4 asks for: a change leaves a record naming what it was and what it became, so a
// mistake can be undone by reading the log rather than by guessing.
TEST_F(AuditAdminTest, APostedChangeIsAuditedWithBeforeAndAfter) {
    admin_->attach_audit_log(ring_);
    const std::string response = post("{\"circuit_breaker.failure_threshold\": 9}");
    EXPECT_NE(response.find("200 OK"), std::string::npos);

    const std::string page = get("/admin/audit");
    EXPECT_NE(page.find("\"method\":\"POST /admin/config\""), std::string::npos);
    EXPECT_NE(page.find("before={"), std::string::npos);
    EXPECT_NE(page.find("after={\\\"circuit_breaker.failure_threshold\\\":9}"), std::string::npos);
}

TEST_F(AuditAdminTest, NamesTheKeysNothingAdopts) {
    auto applier = std::make_shared<ConfigApplier>();
    auto breaker = std::make_shared<CircuitBreaker>();
    ::tinyrpc::governance::internal::attach_circuit_breaker(*applier, breaker);
    admin_->set_config_applier(applier);

    const std::string response =
        post("{\"circuit_breaker.failure_threshold\": 3, \"rate_limiter.burst\": 100}");
    EXPECT_NE(response.find("\"adopted\":1"), std::string::npos);
    EXPECT_NE(response.find("\"unadopted\":[\"rate_limiter.burst\"]"), std::string::npos);
}

// The acceptance E4 was written for: a breaker built before the change answers with the new
// threshold after it, without the process being restarted.
TEST_F(AuditAdminTest, ARunningBreakerAdoptsAThresholdPostedToThePlane) {
    auto applier = std::make_shared<ConfigApplier>();
    auto breaker = std::make_shared<CircuitBreaker>();
    ::tinyrpc::governance::internal::attach_circuit_breaker(*applier, breaker);
    admin_->set_config_applier(applier);
    ASSERT_EQ(breaker->failure_threshold(), 5U);

    post("{\"circuit_breaker.failure_threshold\": 2}");
    EXPECT_EQ(breaker->failure_threshold(), 2U);
    breaker->on_failure(1000);
    breaker->on_failure(1000);
    EXPECT_EQ(breaker->state(), CircuitBreaker::State::Open);
}

}  // namespace
