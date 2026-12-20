// POST /admin/config through the binder: the snapshot is decided before it is stored, so a
// refused value leaves the version, the stored config and the live component on what they had,
// and a key the binder claims never reaches the older applier a second time.
#include "test_socket_compat.hpp"
#include "tinyrpc/http/admin_server.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/audit/audit_log.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/governance/circuit_breaker.hpp"
#include "tinyrpc/governance/internal/config_apply.hpp"
#include "tinyrpc/governance/runtime_config_binder.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"

namespace {

using tinyrpc::DefaultReactor;
using tinyrpc::audit::Record;
using tinyrpc::governance::bind;
using tinyrpc::governance::circuit_breaker_entries;
using tinyrpc::governance::CircuitBreaker;
using tinyrpc::governance::ConfigApplier;
using tinyrpc::governance::ConfigPhase;
using tinyrpc::governance::RuntimeConfigBinder;
using tinyrpc::governance::RuntimeConfigEntry;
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

class AdminRuntimeBinderTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        admin_ = std::make_unique<AdminServer>(reactor_, registry_, options_);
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

    void attach(std::shared_ptr<RuntimeConfigBinder> binder) {
        admin_->set_config_binder(std::move(binder));
    }

    std::string post(std::string_view body) const {
        std::string request = "POST /admin/config HTTP/1.0\r\nAuthorization: Bearer s3cret\r\n";
        request += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
        request += body;
        return http_exchange(admin_->port(), request);
    }

    std::string get_config() const {
        return http_exchange(admin_->port(),
                             "GET /admin/config HTTP/1.0\r\nAuthorization: Bearer s3cret\r\n\r\n");
    }

    static std::uint64_t version_of(const std::string& response) {
        const std::string marker = "\"version\":";
        const std::size_t at = response.find(marker);
        if (at == std::string::npos) {
            return 0;
        }
        std::uint64_t value = 0;
        for (std::size_t index = at + marker.size();
             index < response.size() && response[index] >= '0' && response[index] <= '9'; ++index) {
            value = value * 10 + static_cast<std::uint64_t>(response[index] - '0');
        }
        return value;
    }

    AdminServerOptions options_ = [] {
        AdminServerOptions options;
        options.auth_token = "s3cret";
        return options;
    }();
    DefaultReactor reactor_;
    Registry registry_;
    std::unique_ptr<AdminServer> admin_;
    std::thread loop_;
};

TEST_F(AdminRuntimeBinderTest, AppliesAnAllowedKeyAndAdvancesTheVersion) {
    CircuitBreaker::Options breaker_options;
    breaker_options.failure_threshold = 5;
    auto breaker = std::make_shared<CircuitBreaker>(breaker_options);
    auto binder = std::make_shared<RuntimeConfigBinder>();
    bind(*binder, circuit_breaker_entries(breaker));
    attach(binder);

    const std::string response = post(
        "{\"circuit_breaker.failure_threshold\": 3, \"circuit_breaker.open_window_ms\": 2500}");

    EXPECT_NE(response.find("200"), std::string::npos) << response;
    EXPECT_NE(response.find("\"adopted\":2"), std::string::npos) << response;
    EXPECT_EQ(version_of(response), 1U);
    EXPECT_EQ(breaker->failure_threshold(), 3U);
    EXPECT_EQ(breaker->open_duration_ms(), 2500U);
}

TEST_F(AdminRuntimeBinderTest, ARefusedSnapshotChangesNeitherTheVersionNorTheComponent) {
    // The admin plane's own range check accepts anything up to 100000; the binder registered
    // here is stricter, so a value can be valid for the endpoint and still refused by the
    // process. That is exactly the case the old wiring answered 200 to.
    CircuitBreaker::Options breaker_options;
    breaker_options.failure_threshold = 5;
    auto breaker = std::make_shared<CircuitBreaker>(breaker_options);
    auto binder = std::make_shared<RuntimeConfigBinder>();
    RuntimeConfigEntry strict;
    strict.key = "circuit_breaker.failure_threshold";
    strict.phase = ConfigPhase::GUARD;
    strict.check = [](std::string_view value) -> std::optional<std::string> {
        std::int64_t parsed = 0;
        if (!tinyrpc::governance::runtime_config::parse_int(value, parsed) || parsed > 1000) {
            return std::string("this deployment allows at most one thousand");
        }
        return std::nullopt;
    };
    strict.commit = [breaker](std::string_view value) {
        std::int64_t parsed = 0;
        tinyrpc::governance::runtime_config::parse_int(value, parsed);
        breaker->set_failure_threshold(static_cast<std::uint32_t>(parsed));
    };
    binder->on(std::move(strict));
    attach(binder);

    const std::string refused = post("{\"circuit_breaker.failure_threshold\": 50000}");

    EXPECT_NE(refused.find("400"), std::string::npos) << refused;
    EXPECT_NE(refused.find("config refused"), std::string::npos) << refused;
    EXPECT_NE(refused.find("circuit_breaker.failure_threshold"), std::string::npos) << refused;
    EXPECT_NE(refused.find("at most one thousand"), std::string::npos) << refused;
    EXPECT_EQ(version_of(refused), 0U) << "a refused snapshot must not bump the version";
    EXPECT_EQ(breaker->failure_threshold(), 5U);

    const std::string stored = get_config();
    EXPECT_NE(stored.find("\"version\":0"), std::string::npos) << stored;
    EXPECT_EQ(stored.find("failure_threshold"), std::string::npos) << stored;
}

TEST_F(AdminRuntimeBinderTest, ARefusalIsAuditedWithTheKeyAndTheReason) {
    std::vector<Record> records;
    admin_->set_audit_sink([&records](const Record& record) { records.push_back(record); });
    auto binder = std::make_shared<RuntimeConfigBinder>();
    RuntimeConfigEntry always_refuses;
    always_refuses.key = "log.level";
    always_refuses.phase = ConfigPhase::LIMIT;
    always_refuses.check = [](std::string_view) -> std::optional<std::string> {
        return std::string("log level is pinned in this deployment");
    };
    always_refuses.commit = [](std::string_view) {};
    binder->on(std::move(always_refuses));
    attach(binder);

    ASSERT_NE(post("{\"log.level\":\"debug\"}").find("400"), std::string::npos);

    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records[0].scope, "admin.config");
    EXPECT_NE(records[0].detail.find("refused=log.level"), std::string::npos) << records[0].detail;
    EXPECT_NE(records[0].detail.find("pinned in this deployment"), std::string::npos)
        << records[0].detail;
    EXPECT_EQ(records[0].outcome, tinyrpc::ErrorCode::INVALID_ARGUMENT);
}

TEST_F(AdminRuntimeBinderTest, AKeyTheBinderClaimsNeverReachesTheApplier) {
    CircuitBreaker::Options breaker_options;
    auto breaker = std::make_shared<CircuitBreaker>(breaker_options);
    auto binder = std::make_shared<RuntimeConfigBinder>();
    bind(*binder, circuit_breaker_entries(breaker));
    attach(binder);

    auto applier = std::make_shared<ConfigApplier>();
    std::vector<std::string> reached;
    applier->on("circuit_breaker.failure_threshold", [&reached](std::uint64_t, std::string_view) {
        reached.emplace_back("binder-owned");
    });
    applier->on("log.level", [&reached](std::uint64_t, std::string_view value) {
        reached.push_back("log.level=" + std::string(value));
    });
    admin_->set_config_applier(applier);

    const std::string response =
        post("{\"circuit_breaker.failure_threshold\": 4, \"log.level\":\"debug\"}");

    EXPECT_NE(response.find("200"), std::string::npos) << response;
    EXPECT_NE(response.find("\"adopted\":2"), std::string::npos) << response;
    EXPECT_EQ(breaker->failure_threshold(), 4U);
    ASSERT_EQ(reached.size(), 1U) << "the claimed key must not be applied twice";
    EXPECT_EQ(reached[0], "log.level=\"debug\"");
}

}  // namespace
