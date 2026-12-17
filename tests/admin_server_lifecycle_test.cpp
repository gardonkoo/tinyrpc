// The admin plane's own lifecycle: the answers GET /admin/status gives about the process, and
// what POST /admin/drain does to readiness without closing the socket it answers on.
#include "test_socket_compat.hpp"
#include "tinyrpc/http/admin_server.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

#include <gtest/gtest.h>

#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/version.hpp"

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

class AdminLifecycleTest : public ::testing::Test {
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

    std::string get(std::string_view target,
                    std::string_view authorization = "Bearer s3cret") const {
        std::string request = "GET ";
        request += target;
        request += " HTTP/1.0\r\n";
        if (!authorization.empty()) {
            request += "Authorization: ";
            request += authorization;
            request += "\r\n";
        }
        request += "\r\n";
        return http_exchange(admin_->port(), request);
    }

    std::string post(std::string_view target, std::string_view body,
                     std::string_view authorization = "Bearer s3cret") const {
        std::string request = "POST ";
        request += target;
        request += " HTTP/1.0\r\n";
        if (!authorization.empty()) {
            request += "Authorization: ";
            request += authorization;
            request += "\r\n";
        }
        request += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
        request += body;
        return http_exchange(admin_->port(), request);
    }

    // Records what the plane hands the application. The handler runs on the reactor thread, so
    // the counters are atomics rather than plain members.
    void watch_drains() {
        admin_->set_drain_handler([this](std::chrono::milliseconds grace) {
            last_grace_ms_.store(grace.count(), std::memory_order_release);
            drain_calls_.fetch_add(1, std::memory_order_acq_rel);
        });
    }

    std::string status() const { return get("/admin/status"); }

    DefaultReactor reactor_;
    Registry registry_;
    std::unique_ptr<AdminServer> admin_;
    std::thread loop_;
    std::atomic<int> drain_calls_{0};
    std::atomic<long long> last_grace_ms_{0};
};

TEST_F(AdminLifecycleTest, StatusNeedsTheToken) {
    const std::string response = get("/admin/status", "");
    EXPECT_NE(response.find("401"), std::string::npos);
    EXPECT_EQ(response.find("\"build\""), std::string::npos);
}

TEST_F(AdminLifecycleTest, StatusDescribesTheProcess) {
    const std::string body = status();
    ASSERT_NE(body.find("200 OK"), std::string::npos) << body;
    EXPECT_NE(body.find("\"build\":\"" + std::string(tinyrpc::version()) + "\""), std::string::npos)
        << body;
    EXPECT_NE(body.find("\"uptime_seconds\":"), std::string::npos) << body;
    EXPECT_NE(body.find("\"config_version\":0"), std::string::npos) << body;
    EXPECT_NE(body.find("\"draining\":false"), std::string::npos) << body;
    EXPECT_NE(body.find("\"ready\":true"), std::string::npos) << body;
    EXPECT_NE(body.find("\"requests_total\":"), std::string::npos) << body;
    EXPECT_NE(body.find("\"extra\":{"), std::string::npos) << body;
    // Nothing was ever set through the plane, so there is no accepted level to report.
    EXPECT_EQ(body.find("\"log_level\""), std::string::npos) << body;
    // And no audit ring is attached, so the two audit counters are absent rather than zero:
    // an operator should be able to tell "nothing recorded" from "nothing attached".
    EXPECT_EQ(body.find("\"audit_records\""), std::string::npos) << body;
}

TEST_F(AdminLifecycleTest, StatusFollowsAConfigChange) {
    ASSERT_NE(post("/admin/config", "{\"log.level\":\"debug\"}").find("200 OK"), std::string::npos);
    const std::string body = status();
    EXPECT_NE(body.find("\"config_version\":1"), std::string::npos) << body;
    EXPECT_NE(body.find("\"log_level\":\"debug\""), std::string::npos) << body;
}

TEST_F(AdminLifecycleTest, StatusCarriesWhatTheApplicationReports) {
    admin_->set_status_source(
        [] { return std::map<std::string, std::string>{{"peer", "10.0.0.7"}, {"inflight", "3"}}; });
    const std::string body = status();
    EXPECT_NE(body.find("\"extra\":{\"inflight\":\"3\",\"peer\":\"10.0.0.7\"}"), std::string::npos)
        << body;
}

TEST_F(AdminLifecycleTest, StatusCountsThePlaneRequests) {
    const std::string first = status();
    const std::string second = status();
    const std::size_t marker = second.find("\"requests_total\":");
    ASSERT_NE(marker, std::string::npos) << second;
    const std::uint64_t reported = std::stoull(second.substr(marker + 17));
    // Two status calls and, depending on timing, nothing else: the counter is the plane's own
    // traffic, not the RPC server's.
    EXPECT_GE(reported, 2U);
    EXPECT_NE(first.find("\"requests_total\":"), std::string::npos);
}

TEST_F(AdminLifecycleTest, DrainLeavesTheRotationAndKeepsTheSocketOpen) {
    watch_drains();
    ASSERT_NE(get("/ready").find("200 OK"), std::string::npos);

    const std::string drained = post("/admin/drain", "");
    EXPECT_NE(drained.find("202 Accepted"), std::string::npos) << drained;
    EXPECT_NE(drained.find("\"draining\":true"), std::string::npos) << drained;
    EXPECT_NE(drained.find("\"grace_ms\":5000"), std::string::npos) << drained;
    EXPECT_NE(drained.find("\"already\":false"), std::string::npos) << drained;
    EXPECT_EQ(drain_calls_.load(std::memory_order_acquire), 1);
    EXPECT_EQ(last_grace_ms_.load(std::memory_order_acquire), 5000);

    // Readiness turns negative, liveness does not, and the plane still answers: the instance is
    // out of rotation but has not stopped being a process anyone can inspect.
    const std::string ready = get("/ready");
    EXPECT_NE(ready.find("503 Service Unavailable"), std::string::npos) << ready;
    EXPECT_NE(ready.find("draining"), std::string::npos) << ready;
    EXPECT_NE(get("/health").find("200 OK"), std::string::npos);
    const std::string body = status();
    EXPECT_NE(body.find("\"draining\":true"), std::string::npos) << body;
    EXPECT_NE(body.find("\"ready\":false"), std::string::npos) << body;
}

TEST_F(AdminLifecycleTest, DrainIsIdempotent) {
    watch_drains();
    const std::string first = post("/admin/drain", "");
    const std::string second = post("/admin/drain", "");
    EXPECT_NE(first.find("\"already\":false"), std::string::npos) << first;
    EXPECT_NE(second.find("\"already\":true"), std::string::npos) << second;
    EXPECT_NE(second.find("202 Accepted"), std::string::npos) << second;
    EXPECT_EQ(drain_calls_.load(std::memory_order_acquire), 1);
}

TEST_F(AdminLifecycleTest, DrainNeedsTheToken) {
    watch_drains();
    const std::string response = post("/admin/drain", "", "");
    EXPECT_NE(response.find("401"), std::string::npos) << response;
    EXPECT_EQ(drain_calls_.load(std::memory_order_acquire), 0);
    EXPECT_EQ(admin_->drain_requested(), false);
    EXPECT_NE(get("/ready").find("200 OK"), std::string::npos);
}

TEST_F(AdminLifecycleTest, DrainHonoursTheRequestedGrace) {
    watch_drains();
    const std::string response = post("/admin/drain", "{\"grace_ms\":250}");
    EXPECT_NE(response.find("\"grace_ms\":250"), std::string::npos) << response;
    EXPECT_EQ(last_grace_ms_.load(std::memory_order_acquire), 250);
}

TEST_F(AdminLifecycleTest, DrainRejectsAGraceOutOfRange) {
    watch_drains();
    const std::string negative = post("/admin/drain", "{\"grace_ms\":-1}");
    EXPECT_NE(negative.find("400 Bad Request"), std::string::npos) << negative;
    EXPECT_NE(negative.find("invalid value for grace_ms"), std::string::npos) << negative;
    const std::string too_long = post("/admin/drain", "{\"grace_ms\":300001}");
    EXPECT_NE(too_long.find("400 Bad Request"), std::string::npos) << too_long;
    // A refused request changes nothing: the plane is still ready and nothing ran.
    EXPECT_EQ(drain_calls_.load(std::memory_order_acquire), 0);
    EXPECT_NE(get("/ready").find("200 OK"), std::string::npos);
}

TEST_F(AdminLifecycleTest, DrainRejectsAMalformedBody) {
    watch_drains();
    const std::string array = post("/admin/drain", "[]");
    EXPECT_NE(array.find("400 Bad Request"), std::string::npos) << array;
    EXPECT_NE(array.find("invalid json object"), std::string::npos) << array;
    const std::string wrong_type = post("/admin/drain", "{\"grace_ms\":\"soon\"}");
    EXPECT_NE(wrong_type.find("400 Bad Request"), std::string::npos) << wrong_type;
    EXPECT_NE(wrong_type.find("invalid value for grace_ms"), std::string::npos) << wrong_type;
    EXPECT_EQ(drain_calls_.load(std::memory_order_acquire), 0);
}

}  // namespace
