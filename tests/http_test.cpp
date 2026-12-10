#include "tinyrpc/http/admin_server.hpp"
#include "tinyrpc/http/http_message.hpp"

#include <sys/socket.h>
#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/epoll_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::EpollReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::http::AdminServer;
using tinyrpc::http::HttpMethod;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::parse_http_request;
using tinyrpc::metrics::Registry;

TEST(HttpMessageTest, ParsesGetWithQuery) {
    const std::string raw = "GET /metrics?window=5 HTTP/1.1\r\nHost: localhost\r\n\r\n";
    const auto parsed = parse_http_request(BufferView{std::string_view(raw)});
    ASSERT_TRUE(parsed.has_value()) << std::string(tinyrpc::to_string(parsed.error()));
    EXPECT_EQ(parsed->method, HttpMethod::GET);
    EXPECT_EQ(parsed->path, "/metrics");
    EXPECT_EQ(parsed->query, "window=5");
    EXPECT_EQ(parsed->minor_version, 1);
    EXPECT_EQ(parsed->encoded_size, raw.size());
    EXPECT_TRUE(parsed->keep_alive());
}

TEST(HttpMessageTest, ParsesPostBody) {
    const std::string raw = "POST /admin/config HTTP/1.0\r\nContent-Length: 7\r\n\r\n{\"a\":1}";
    const auto parsed = parse_http_request(BufferView{std::string_view(raw)});
    ASSERT_TRUE(parsed.has_value()) << std::string(tinyrpc::to_string(parsed.error()));
    EXPECT_EQ(parsed->method, HttpMethod::POST);
    EXPECT_EQ(parsed->body, "{\"a\":1}");
    EXPECT_FALSE(parsed->keep_alive());
}

TEST(HttpMessageTest, ReportsTruncatedPrefixes) {
    const auto headers_only = parse_http_request(BufferView("GET / HTTP/1."));
    ASSERT_FALSE(headers_only.has_value());
    EXPECT_EQ(headers_only.error(), ErrorCode::TRUNCATED);

    const std::string body_missing = "POST /admin/config HTTP/1.1\r\nContent-Length: 10\r\n\r\n{}";
    const auto parsed = parse_http_request(BufferView{std::string_view(body_missing)});
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error(), ErrorCode::TRUNCATED);
}

TEST(HttpMessageTest, RejectsUnsupportedShapes) {
    const std::string put = "PUT /x HTTP/1.1\r\n\r\n";
    EXPECT_EQ(parse_http_request(BufferView{std::string_view(put)}).error(),
              ErrorCode::HTTP_METHOD_NOT_ALLOWED);

    const std::string chunked = "POST /x HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n";
    EXPECT_EQ(parse_http_request(BufferView{std::string_view(chunked)}).error(),
              ErrorCode::HTTP_MALFORMED_REQUEST);

    const std::string bad_header = "GET / HTTP/1.1\r\nNoColon\r\n\r\n";
    EXPECT_EQ(parse_http_request(BufferView{std::string_view(bad_header)}).error(),
              ErrorCode::HTTP_MALFORMED_REQUEST);

    const std::string too_large_body = "POST /x HTTP/1.1\r\nContent-Length: 999999999\r\n\r\n";
    EXPECT_EQ(parse_http_request(BufferView{std::string_view(too_large_body)}).error(),
              ErrorCode::HTTP_BODY_TOO_LARGE);
}

TEST(HttpMessageTest, SerializesResponses) {
    HttpResponse response;
    response.status = 404;
    response.body = "nope";
    const std::string wire = response.serialize(false);
    EXPECT_NE(wire.find("HTTP/1.0 404 Not Found\r\n"), std::string::npos);
    EXPECT_NE(wire.find("Content-Length: 4\r\n"), std::string::npos);
    EXPECT_NE(wire.find("Connection: close\r\n"), std::string::npos);
    EXPECT_EQ(wire.substr(wire.size() - 4), "nope");
}

TEST(MetricsRegistryTest, RendersPrometheusFamilies) {
    Registry registry;
    ASSERT_TRUE(registry.add_counter("tinyrpc_requests_total", "requests served", 3).has_value());
    ASSERT_TRUE(registry.set_gauge("tinyrpc_live_connections", "live peers", 2.0).has_value());
    EXPECT_EQ(registry.counter("tinyrpc_requests_total"), 3U);

    const std::string text = registry.render();
    EXPECT_NE(text.find("# TYPE tinyrpc_requests_total counter"), std::string::npos);
    EXPECT_NE(text.find("tinyrpc_requests_total 3"), std::string::npos);
    EXPECT_NE(text.find("# TYPE tinyrpc_live_connections gauge"), std::string::npos);

    EXPECT_FALSE(registry.add_counter("bad name", "x").has_value());
}

TEST(MetricsRegistryTest, RendersLabeledFamilyAndEscapesValues) {
    Registry registry;
    ASSERT_TRUE(registry
                    .add_counter("tinyrpc_method_calls_total", "calls",
                                 {{"method", "Echo"}, {"service", "EchoSvc"}})
                    .has_value());
    ASSERT_TRUE(registry
                    .add_counter("tinyrpc_method_calls_total", "calls",
                                 {{"method", "Echo"}, {"service", "EchoSvc"}}, 4)
                    .has_value());

    const std::string text = registry.render();
    // Exactly one family header even though the family has one labeled series.
    EXPECT_NE(text.find("# HELP tinyrpc_method_calls_total calls\n"), std::string::npos);
    EXPECT_NE(text.find("# TYPE tinyrpc_method_calls_total counter\n"), std::string::npos);
    const std::string header = "# TYPE tinyrpc_method_calls_total counter";
    EXPECT_EQ(text.find(header, text.find(header) + 1), std::string::npos);
    EXPECT_NE(text.find("tinyrpc_method_calls_total{method=\"Echo\",service=\"EchoSvc\"} 5"),
              std::string::npos);

    // The unlabeled lookup does not see the labeled series.
    EXPECT_EQ(registry.counter("tinyrpc_method_calls_total"), 0U);

    // Values with quotes and backslashes are escaped, not injected verbatim.
    ASSERT_TRUE(
        registry.add_counter("tinyrpc_odd_total", "odd", {{"path", "a\"b\\c"}}).has_value());
    EXPECT_NE(registry.render().find("path=\"a\\\"b\\\\c\""), std::string::npos);

    // Label validation rejects malformed names and duplicate keys.
    EXPECT_FALSE(registry.add_counter("tinyrpc_bad_total", "x", {{"1bad", "v"}}).has_value());
    EXPECT_FALSE(
        registry.add_counter("tinyrpc_dup_total", "x", {{"a", "1"}, {"a", "2"}}).has_value());
}

TEST(MetricsRegistryTest, HistogramBucketsSumAndCount) {
    Registry registry;
    ASSERT_TRUE(
        registry.observe_histogram("tinyrpc_handler_seconds", "latency", 0.003).has_value());
    ASSERT_TRUE(registry.observe_histogram("tinyrpc_handler_seconds", "latency", 0.02).has_value());
    ASSERT_TRUE(registry.observe_histogram("tinyrpc_handler_seconds", "latency", 10.0).has_value());

    const std::string text = registry.render();
    EXPECT_NE(text.find("# TYPE tinyrpc_handler_seconds histogram"), std::string::npos);
    // Cumulative buckets: +Inf counts every observation.
    EXPECT_NE(text.find("tinyrpc_handler_seconds_bucket{le=\"+Inf\"} 3"), std::string::npos);
    EXPECT_NE(text.find("tinyrpc_handler_seconds_count 3"), std::string::npos);
    EXPECT_NE(text.find("tinyrpc_handler_seconds_sum "), std::string::npos);
    // The 10 s observation overflows every finite bucket, so le=5 holds two.
    EXPECT_NE(text.find("tinyrpc_handler_seconds_bucket{le=\"5\"} 2"), std::string::npos);

    // Reusing a histogram name for a counter is rejected.
    EXPECT_FALSE(registry.add_counter("tinyrpc_handler_seconds", "x").has_value());
}

// Sends a raw request to an admin port and returns whatever the peer wrote back
// before closing. Shared by the plain and the authenticated admin fixtures.
std::string http_exchange(std::uint16_t port, std::string_view request) {
    auto socket = tinyrpc::connect_tcp("127.0.0.1", port, 1000);
    if (!socket.has_value()) {
        return std::string();
    }
    std::size_t offset = 0;
    while (offset < request.size()) {
        const ssize_t sent =
            ::send(socket->get(), request.data() + offset, request.size() - offset, MSG_NOSIGNAL);
        if (sent <= 0) {
            return std::string();
        }
        offset += static_cast<std::size_t>(sent);
    }
    std::string response;
    char chunk[1024];
    for (;;) {
        const ssize_t received = ::recv(socket->get(), chunk, sizeof(chunk), 0);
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
            if (::poll(&pending, 1, 1000) <= 0) {
                break;
            }
            continue;
        }
        break;
    }
    return response;
}

class AdminServerTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        ASSERT_TRUE(admin_.start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        admin_.stop();
    }

    std::string exchange(std::string_view request) const {
        return http_exchange(admin_.port(), request);
    }

    EpollReactor reactor_;
    Registry registry_;
    AdminServer admin_{reactor_, registry_};
    std::thread loop_;
};

TEST_F(AdminServerTest, ServesHealthAndMetrics) {
    const std::string health = exchange("GET /health HTTP/1.0\r\n\r\n");
    EXPECT_NE(health.find("HTTP/1.0 200 OK"), std::string::npos);
    EXPECT_NE(health.find("\r\n\r\nok"), std::string::npos);

    ASSERT_TRUE(registry_.add_counter("tinyrpc_admin_test_total", "admin test", 1).has_value());
    const std::string metrics = exchange("GET /metrics HTTP/1.0\r\n\r\n");
    EXPECT_NE(metrics.find("tinyrpc_admin_test_total 1"), std::string::npos);
}

TEST_F(AdminServerTest, RefreshesLiveGaugesOnScrape) {
    admin_.set_metrics_refresher([](tinyrpc::metrics::Registry& registry) {
        (void)registry.set_gauge("tinyrpc_server_active_connections", "Live server connections",
                                 3.0);
    });
    const std::string metrics = exchange("GET /metrics HTTP/1.0\r\n\r\n");
    EXPECT_NE(metrics.find("tinyrpc_server_active_connections 3"), std::string::npos);
}

TEST_F(AdminServerTest, AppliesAllowlistedConfigAndBumpsVersion) {
    std::uint64_t observed_version = 0;
    admin_.set_change_callback(
        [&observed_version](std::uint64_t version, const std::map<std::string, std::string>&) {
            observed_version = version;
        });

    const std::string body = "{\"log.level\":\"debug\",\"rate_limiter.burst\":32}";
    const std::string response =
        exchange("POST /admin/config HTTP/1.0\r\nContent-Length: " + std::to_string(body.size()) +
                 "\r\n\r\n" + body);
    EXPECT_NE(response.find("HTTP/1.0 200 OK"), std::string::npos);
    EXPECT_NE(response.find("\"version\":1"), std::string::npos);
    EXPECT_EQ(admin_.version(), 1U);
    EXPECT_EQ(observed_version, 1U);
    EXPECT_EQ(admin_.value("log.level"), "\"debug\"");

    const std::string config = exchange("GET /admin/config HTTP/1.0\r\n\r\n");
    EXPECT_NE(config.find("\"version\":1"), std::string::npos);
    EXPECT_NE(config.find("\"log.level\":\"debug\""), std::string::npos);
}

TEST_F(AdminServerTest, RejectsReadOnlyAndInvalidConfig) {
    const std::string read_only = "{\"server.listen_port\":9000}";
    const std::string rejected = exchange(
        "POST /admin/config HTTP/1.0\r\nContent-Length: " + std::to_string(read_only.size()) +
        "\r\n\r\n" + read_only);
    EXPECT_NE(rejected.find("HTTP/1.0 400 Bad Request"), std::string::npos);
    EXPECT_NE(rejected.find("read only key"), std::string::npos);
    EXPECT_EQ(admin_.version(), 0U);

    const std::string unknown = "{\"log.level\":\"verbose\"}";
    const std::string invalid = exchange("POST /admin/config HTTP/1.0\r\nContent-Length: " +
                                         std::to_string(unknown.size()) + "\r\n\r\n" + unknown);
    EXPECT_NE(invalid.find("HTTP/1.0 400 Bad Request"), std::string::npos);
    EXPECT_EQ(admin_.version(), 0U);
}

TEST_F(AdminServerTest, ReturnsNotFoundForUnknownRoutes) {
    const std::string response = exchange("GET /nope HTTP/1.0\r\n\r\n");
    EXPECT_NE(response.find("HTTP/1.0 404 Not Found"), std::string::npos);
}

// A plane that is reachable beyond the loopback interface must not answer a
// scrape or a config write without the bearer token.
class AdminServerAuthTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        tinyrpc::http::AdminServerOptions options;
        options.auth_token = "dGhpcy1pcy1hLXRva2Vu";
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

    std::string exchange(std::string_view request) const {
        return http_exchange(admin_->port(), request);
    }

    EpollReactor reactor_;
    Registry registry_;
    std::unique_ptr<AdminServer> admin_;
    std::thread loop_;
};

TEST_F(AdminServerAuthTest, RejectsScrapesWithoutTheToken) {
    ASSERT_TRUE(registry_.add_counter("tinyrpc_admin_secret_total", "admin test", 7).has_value());

    const std::string missing = exchange("GET /metrics HTTP/1.0\r\n\r\n");
    EXPECT_NE(missing.find("HTTP/1.0 401 Unauthorized"), std::string::npos);
    EXPECT_NE(missing.find("WWW-Authenticate: Bearer"), std::string::npos);
    EXPECT_EQ(missing.find("tinyrpc_admin_secret_total"), std::string::npos);

    const std::string wrong =
        exchange("GET /metrics HTTP/1.0\r\nAuthorization: Bearer nope\r\n\r\n");
    EXPECT_NE(wrong.find("HTTP/1.0 401 Unauthorized"), std::string::npos);

    // The scheme is case insensitive, the token is not.
    const std::string accepted =
        exchange("GET /metrics HTTP/1.0\r\nAuthorization: bearer dGhpcy1pcy1hLXRva2Vu\r\n\r\n");
    EXPECT_NE(accepted.find("HTTP/1.0 200 OK"), std::string::npos);
    EXPECT_NE(accepted.find("tinyrpc_admin_secret_total 7"), std::string::npos);
}

TEST_F(AdminServerAuthTest, KeepsHealthOpenForProbes) {
    const std::string health = exchange("GET /health HTTP/1.0\r\n\r\n");
    EXPECT_NE(health.find("HTTP/1.0 200 OK"), std::string::npos);
    EXPECT_NE(health.find("\r\n\r\nok"), std::string::npos);
}

TEST_F(AdminServerAuthTest, RejectsConfigWritesWithoutTheToken) {
    const std::string body = "{\"log.level\":\"debug\"}";
    const std::string denied =
        exchange("POST /admin/config HTTP/1.0\r\nContent-Length: " + std::to_string(body.size()) +
                 "\r\n\r\n" + body);
    EXPECT_NE(denied.find("HTTP/1.0 401 Unauthorized"), std::string::npos);
    EXPECT_EQ(admin_->version(), 0U);

    const std::string read_only = exchange("GET /admin/config HTTP/1.0\r\n\r\n");
    EXPECT_NE(read_only.find("HTTP/1.0 401 Unauthorized"), std::string::npos);
}

TEST_F(AdminServerAuthTest, ProtectsHealthWhenConfigured) {
    EpollReactor reactor;
    Registry registry;
    ASSERT_TRUE(reactor.open().has_value());
    tinyrpc::http::AdminServerOptions options;
    options.auth_token = "dGhpcy1pcy1hLXRva2Vu";
    options.protect_health = true;
    AdminServer admin(reactor, registry, options);
    ASSERT_TRUE(admin.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    const std::string response = http_exchange(admin.port(), "GET /health HTTP/1.0\r\n\r\n");
    const std::string accepted = http_exchange(
        admin.port(), "GET /health HTTP/1.0\r\nAuthorization: Bearer dGhpcy1pcy1hLXRva2Vu\r\n\r\n");

    reactor.stop();
    loop.join();
    admin.stop();
    EXPECT_NE(response.find("HTTP/1.0 401 Unauthorized"), std::string::npos);
    EXPECT_NE(accepted.find("HTTP/1.0 200 OK"), std::string::npos);
}

// Binding beyond the loopback interface is an explicit decision, and it is only
// allowed once a token is configured.
TEST(AdminServerPolicyTest, RefusesToBindARemoteAddressByDefault) {
    EpollReactor reactor;
    Registry registry;
    ASSERT_TRUE(reactor.open().has_value());
    AdminServer admin(reactor, registry);
    const tinyrpc::Expected<void> started = admin.start("0.0.0.0", 0);
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error(), tinyrpc::ErrorCode::INVALID_ARGUMENT);
}

TEST(AdminServerPolicyTest, RefusesARemoteAddressWithoutAToken) {
    EpollReactor reactor;
    Registry registry;
    ASSERT_TRUE(reactor.open().has_value());
    tinyrpc::http::AdminServerOptions options;
    options.allow_remote = true;
    AdminServer admin(reactor, registry, options);
    const tinyrpc::Expected<void> started = admin.start("0.0.0.0", 0);
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error(), tinyrpc::ErrorCode::INVALID_ARGUMENT);
}

}  // namespace
