#include "test_socket_compat.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/http/admin_server.hpp"
#include "tinyrpc/http/http_client.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

#include <gtest/gtest.h>
#include <cerrno>  // IWYU pragma: keep
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::http::AdminServer;
namespace codes = tinyrpc::http::codes;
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
    // An empty method is malformed. Whether a known method has a route is the
    // dispatcher's decision, not the parser's: the token model keeps the parser
    // out of the 405/501 call (#113).
    const std::string empty_method = " /x HTTP/1.1\r\n\r\n";
    EXPECT_EQ(parse_http_request(BufferView{std::string_view(empty_method)}).error(),
              ErrorCode::HTTP_MALFORMED_REQUEST);

    const std::string unsupported_coding = "POST /x HTTP/1.1\r\nTransfer-Encoding: gzip\r\n\r\n";
    EXPECT_EQ(parse_http_request(BufferView{std::string_view(unsupported_coding)}).error(),
              ErrorCode::HTTP_PROTOCOL_UNSUPPORTED);

    // Both framings on one message: whichever reading this parser picks, the next hop may
    // pick the other one, so the message is refused instead of guessed at.
    const std::string both_framings =
        "POST /x HTTP/1.1\r\nTransfer-Encoding: chunked\r\nContent-Length: 5\r\n\r\n";
    EXPECT_EQ(parse_http_request(BufferView{std::string_view(both_framings)}).error(),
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
    response.status = codes::NOT_FOUND;
    response.body = "nope";
    const std::string wire = response.serialize(1, false);
    EXPECT_NE(wire.find("HTTP/1.1 404 Not Found\r\n"), std::string::npos);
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

    DefaultReactor reactor_;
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

    DefaultReactor reactor_;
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
    DefaultReactor reactor;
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
    DefaultReactor reactor;
    Registry registry;
    ASSERT_TRUE(reactor.open().has_value());
    AdminServer admin(reactor, registry);
    const tinyrpc::Expected<void> started = admin.start("0.0.0.0", 0);
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error(), tinyrpc::ErrorCode::INVALID_ARGUMENT);
}

TEST(AdminServerPolicyTest, RefusesARemoteAddressWithoutAToken) {
    DefaultReactor reactor;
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

// ---- merged from tests/http_keepalive_test.cpp ----

namespace http_keepalive_test {

using tinyrpc::DefaultReactor;
using tinyrpc::Expected;
using tinyrpc::FdGuard;
using tinyrpc::http::HttpMethod;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::HttpServer;

bool write_all(tinyrpc::NativeSocket fd, std::string_view data) {
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t sent = tinyrpc::test::send_bytes(
            fd, data.data() + offset, data.size() - offset, tinyrpc::SEND_NO_SIGNAL_FLAGS);
        if (sent > 0) {
            offset += static_cast<std::size_t>(sent);
            continue;
        }
        if (sent < 0 && errno == EINTR) {
            continue;
        }
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            pollfd pending{};
            pending.fd = fd;
            pending.events = POLLOUT;
            if (tinyrpc::test::poll(&pending, 1, 1000) <= 0) {
                return false;
            }
            continue;
        }
        return false;
    }
    return true;
}

bool iequals(std::string_view left, std::string_view right) {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.size(); ++index) {
        const auto a = static_cast<unsigned char>(left[index]);
        const auto b = static_cast<unsigned char>(right[index]);
        const auto lower_a = (a >= 'A' && a <= 'Z') ? static_cast<unsigned char>(a + 32) : a;
        const auto lower_b = (b >= 'A' && b <= 'Z') ? static_cast<unsigned char>(b + 32) : b;
        if (lower_a != lower_b) {
            return false;
        }
    }
    return true;
}

std::string_view trim_view(std::string_view text) {
    std::size_t begin = 0;
    while (begin < text.size() && (text[begin] == ' ' || text[begin] == '\t')) {
        ++begin;
    }
    std::size_t end = text.size();
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t')) {
        --end;
    }
    return text.substr(begin, end - begin);
}

struct HttpReply {
    int status = 0;
    std::string body;
    bool keep_alive = false;
    bool eof = false;
};

// One connection's reply stream. Answers arrive back to back on a pipelined connection, so
// a single read() can hold several of them: the tail is kept for the next call instead of
// being dropped with the rest of the chunk.
class ReplyReader {
public:
    explicit ReplyReader(tinyrpc::NativeSocket fd) : fd_(fd) {}

    // Reads one full response. On peer EOF before a complete body the result is flagged
    // with eof = true.
    HttpReply read(int timeout_ms = 1000) {
        HttpReply result;
        while (buffer_.find("\r\n\r\n") == std::string::npos) {
            if (!fill(result, timeout_ms)) {
                return result;
            }
        }

        const std::size_t head_end = buffer_.find("\r\n\r\n");
        const std::string headers = buffer_.substr(0, head_end);

        const std::size_t first_space = headers.find(' ');
        const std::size_t second_space = headers.find(' ', first_space + 1);
        if (first_space != std::string::npos && second_space != std::string::npos) {
            result.status =
                std::stoi(headers.substr(first_space + 1, second_space - first_space - 1));
        }

        std::size_t content_length = 0;
        std::size_t line_begin = 0;
        while (line_begin < headers.size()) {
            const std::size_t line_end = headers.find("\r\n", line_begin);
            const std::size_t stop = line_end == std::string::npos ? headers.size() : line_end;
            const std::string_view header_line(headers.data() + line_begin, stop - line_begin);
            const std::size_t colon = header_line.find(':');
            if (colon != std::string::npos) {
                const std::string_view name = trim_view(header_line.substr(0, colon));
                const std::string_view value = trim_view(header_line.substr(colon + 1));
                if (iequals(name, "content-length")) {
                    content_length = std::stoul(std::string(value));
                } else if (iequals(name, "connection")) {
                    result.keep_alive = iequals(value, "keep-alive");
                }
            }
            line_begin = stop + 2;
        }

        const std::size_t body_start = head_end + 4;
        while (buffer_.size() < body_start + content_length) {
            if (!fill(result, timeout_ms)) {
                return result;
            }
        }
        result.body = buffer_.substr(body_start, content_length);
        buffer_.erase(0, body_start + content_length);
        return result;
    }

private:
    bool fill(HttpReply& result, int timeout_ms) {
        pollfd pending{};
        pending.fd = fd_;
        pending.events = POLLIN;
        if (tinyrpc::test::poll(&pending, 1, timeout_ms) <= 0) {
            return false;
        }
        char chunk[2048];
        const ssize_t received = tinyrpc::test::recv_bytes(fd_, chunk, sizeof(chunk), 0);
        if (received == 0) {
            result.eof = true;
            return false;
        }
        if (received < 0) {
            return errno == EINTR;
        }
        buffer_.append(chunk, static_cast<std::size_t>(received));
        return true;
    }

    tinyrpc::NativeSocket fd_;
    std::string buffer_;
};

// One reply off a fresh stream: the convenience form for request/answer tests that never
// hold more than one answer in flight.
HttpReply read_reply(tinyrpc::NativeSocket fd, int timeout_ms = 1000) {
    return ReplyReader(fd).read(timeout_ms);
}

bool wait_eof(tinyrpc::NativeSocket fd, int timeout_ms) {
    pollfd pending{};
    pending.fd = fd;
    pending.events = POLLIN;
    const int step = 50;
    int waited = 0;
    while (waited < timeout_ms) {
        if (tinyrpc::test::poll(&pending, 1, step) > 0) {
            char byte = 0;
            const ssize_t received = tinyrpc::test::recv_bytes(fd, &byte, 1, 0);
            if (received == 0) {
                return true;
            }
            if (received < 0 && errno == EINTR) {
                continue;
            }
            if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                waited += step;
                continue;
            }
            return false;
        }
        waited += step;
    }
    return false;
}

class KeepAliveTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        (void)server_.route(HttpMethod::GET, "/alpha", [](const HttpRequest&) {
            HttpResponse response;
            response.body = "alpha-body";
            return response;
        });
        (void)server_.route(HttpMethod::GET, "/beta", [](const HttpRequest&) {
            HttpResponse response;
            response.body = "beta-body";
            return response;
        });
        (void)server_.route(HttpMethod::POST, "/alpha", [](const HttpRequest& request) {
            HttpResponse response;
            response.body = request.body;
            return response;
        });
        ASSERT_TRUE(server_.start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_.stop();
    }

    Expected<FdGuard> connect() { return tinyrpc::connect_tcp("127.0.0.1", server_.port(), 1000); }

    DefaultReactor reactor_;
    HttpServer server_{reactor_};
    std::thread loop_;
};

TEST_F(KeepAliveTest, ReusesConnectionForTwoGetRequests) {
    auto socket = connect();
    ASSERT_TRUE(socket.has_value());

    const std::string first = "GET /alpha HTTP/1.1\r\nHost: localhost\r\n\r\n";
    ASSERT_TRUE(write_all(socket->get(), first));
    const HttpReply reply_one = read_reply(socket->get());
    ASSERT_FALSE(reply_one.eof);
    EXPECT_EQ(reply_one.status, 200);
    EXPECT_EQ(reply_one.body, "alpha-body");
    EXPECT_TRUE(reply_one.keep_alive);

    const std::string second = "GET /beta HTTP/1.1\r\nHost: localhost\r\n\r\n";
    ASSERT_TRUE(write_all(socket->get(), second));
    const HttpReply reply_two = read_reply(socket->get());
    ASSERT_FALSE(reply_two.eof);
    EXPECT_EQ(reply_two.status, 200);
    EXPECT_EQ(reply_two.body, "beta-body");
    EXPECT_TRUE(reply_two.keep_alive);
}

TEST_F(KeepAliveTest, ClosesAfterIdleTimeout) {
    server_.set_keep_alive_idle_timeout_ms(200);
    auto socket = connect();
    ASSERT_TRUE(socket.has_value());

    const std::string request = "GET /alpha HTTP/1.1\r\nHost: localhost\r\n\r\n";
    ASSERT_TRUE(write_all(socket->get(), request));
    const HttpReply reply = read_reply(socket->get());
    ASSERT_FALSE(reply.eof);
    EXPECT_TRUE(reply.keep_alive);

    EXPECT_TRUE(wait_eof(socket->get(), 2000));
    EXPECT_EQ(server_.connection_count(), 0U);
}

TEST_F(KeepAliveTest, ClosesAfterMaxRequestsPerConnection) {
    server_.set_max_requests_per_connection(2);
    auto socket = connect();
    ASSERT_TRUE(socket.has_value());

    const std::string first = "GET /alpha HTTP/1.1\r\nHost: localhost\r\n\r\n";
    ASSERT_TRUE(write_all(socket->get(), first));
    const HttpReply reply_one = read_reply(socket->get());
    ASSERT_FALSE(reply_one.eof);
    EXPECT_EQ(reply_one.body, "alpha-body");
    EXPECT_TRUE(reply_one.keep_alive);

    const std::string second = "GET /beta HTTP/1.1\r\nHost: localhost\r\n\r\n";
    ASSERT_TRUE(write_all(socket->get(), second));
    const HttpReply reply_two = read_reply(socket->get());
    ASSERT_FALSE(reply_two.eof);
    EXPECT_EQ(reply_two.body, "beta-body");
    EXPECT_FALSE(reply_two.keep_alive);

    EXPECT_TRUE(wait_eof(socket->get(), 1000));
}

TEST_F(KeepAliveTest, ContinuesAfterPartialRequest) {
    auto socket = connect();
    ASSERT_TRUE(socket.has_value());

    const std::string body = "hello-world";
    const std::string full =
        "POST /alpha HTTP/1.1\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" +
        body;
    ASSERT_TRUE(write_all(socket->get(), full.substr(0, 16)));
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    ASSERT_TRUE(write_all(socket->get(), full.substr(16)));

    const HttpReply reply = read_reply(socket->get());
    ASSERT_FALSE(reply.eof);
    EXPECT_EQ(reply.status, 200);
    EXPECT_EQ(reply.body, body);
}

TEST_F(KeepAliveTest, ConnectionCloseHeaderClosesImmediately) {
    auto socket = connect();
    ASSERT_TRUE(socket.has_value());

    const std::string request =
        "GET /alpha HTTP/1.1\r\nConnection: close\r\nHost: localhost\r\n\r\n";
    ASSERT_TRUE(write_all(socket->get(), request));
    const HttpReply reply = read_reply(socket->get());
    ASSERT_FALSE(reply.eof);
    EXPECT_EQ(reply.status, 200);
    EXPECT_FALSE(reply.keep_alive);

    EXPECT_TRUE(wait_eof(socket->get(), 1000));
}

TEST_F(KeepAliveTest, DisabledKeepAliveRestoresOneShot) {
    server_.set_keep_alive_enabled(false);
    auto socket = connect();
    ASSERT_TRUE(socket.has_value());

    const std::string request = "GET /alpha HTTP/1.1\r\nHost: localhost\r\n\r\n";
    ASSERT_TRUE(write_all(socket->get(), request));
    const HttpReply reply = read_reply(socket->get());
    ASSERT_FALSE(reply.eof);
    EXPECT_EQ(reply.status, 200);
    EXPECT_FALSE(reply.keep_alive);

    EXPECT_TRUE(wait_eof(socket->get(), 1000));
}

}  // namespace http_keepalive_test

// ---- merged from tests/http_lifecycle_test.cpp ----
// Lifecycle paths that only show up on the clock or during shutdown: a peer that
// stops answering, a server that is draining, and a keep-alive connection that
// nobody uses again.

namespace http_lifecycle_test {

using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::FdGuard;
using tinyrpc::http::HttpClient;
using tinyrpc::http::HttpClientOptions;
using tinyrpc::http::HttpMethod;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::HttpServer;

// Accepts one connection, reads the request and then says nothing at all until
// the hold expires, which is what a stalled backend looks like to the client.
// The server reads ahead of a client only as far as the connection is allowed to grow. A
// peer that pushes past the cap is answered once and disconnected: the bytes are refused,
// not buffered, so what a slow reader costs is bounded by the cap.
// The raw-socket helpers live with the keep-alive fixture; these tests read replies the
// same way, so they borrow them instead of growing a second copy.
using http_keepalive_test::HttpReply;
using http_keepalive_test::read_reply;
using http_keepalive_test::ReplyReader;
using http_keepalive_test::wait_eof;
using http_keepalive_test::write_all;

HttpServer::Options small_input_options() {
    HttpServer::Options options;
    options.limits.max_pending_input_size = 8U * 1024U;
    return options;
}

void register_alpha_route(HttpServer& server) {
    (void)server.route(HttpMethod::GET, "/alpha", [](const HttpRequest&) {
        HttpResponse response;
        response.body = "alpha-body";
        return response;
    });
}

class InputLimitTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        register_alpha_route(server_);
        ASSERT_TRUE(server_.start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_.stop();
    }

    ~InputLimitTest() override = default;

    Expected<FdGuard> connect() { return tinyrpc::connect_tcp("127.0.0.1", server_.port(), 1000); }

    DefaultReactor reactor_;
    HttpServer server_{reactor_};
    std::thread loop_;
};

class SmallInputCapTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        register_alpha_route(server_);
        ASSERT_TRUE(server_.start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_.stop();
    }

    ~SmallInputCapTest() override = default;

    Expected<FdGuard> connect() { return tinyrpc::connect_tcp("127.0.0.1", server_.port(), 1000); }

    DefaultReactor reactor_;
    HttpServer server_{reactor_, small_input_options()};
    std::thread loop_;
};

// A burst that fits in the socket but not in the server's patience: the first
// HTTP_MAX_PIPELINED_REQUESTS are answered, the next one is refused as busy, and the
// connection is closed instead of the tail being queued.
TEST_F(InputLimitTest, RefusesAPipelinedFloodWith503) {
    auto socket = connect();
    ASSERT_TRUE(socket.has_value());
    ReplyReader reader(socket->get());

    const std::string request = "GET /alpha HTTP/1.1\r\nHost: localhost\r\n\r\n";
    std::string burst;
    const std::size_t planned = tinyrpc::HTTP_MAX_PIPELINED_REQUESTS + 8;
    for (std::size_t index = 0; index < planned; ++index) {
        burst += request;
    }
    ASSERT_TRUE(write_all(socket->get(), burst));

    for (std::size_t index = 0; index < tinyrpc::HTTP_MAX_PIPELINED_REQUESTS; ++index) {
        const HttpReply reply = reader.read();
        ASSERT_FALSE(reply.eof) << "request " << index;
        EXPECT_EQ(reply.status, 200);
        EXPECT_TRUE(reply.keep_alive);
    }
    const HttpReply refused = reader.read();
    ASSERT_FALSE(refused.eof);
    EXPECT_EQ(refused.status, 503);
    EXPECT_FALSE(refused.keep_alive);
    EXPECT_TRUE(wait_eof(socket->get(), 2000));
}

// The depth is per burst, not per connection: a connection that has already been busy is
// not retired for it, so a long-lived client that pipelines in rounds keeps working.
TEST_F(InputLimitTest, StartsTheBurstDepthOverOnceTheBufferDrains) {
    auto socket = connect();
    ASSERT_TRUE(socket.has_value());
    ReplyReader reader(socket->get());

    const std::string request = "GET /alpha HTTP/1.1\r\nHost: localhost\r\n\r\n";
    for (int round = 0; round < 2; ++round) {
        std::string burst;
        for (std::size_t index = 0; index < tinyrpc::HTTP_MAX_PIPELINED_REQUESTS; ++index) {
            burst += request;
        }
        ASSERT_TRUE(write_all(socket->get(), burst));
        for (std::size_t index = 0; index < tinyrpc::HTTP_MAX_PIPELINED_REQUESTS; ++index) {
            const HttpReply reply = reader.read();
            ASSERT_FALSE(reply.eof) << "round " << round << " request " << index;
            EXPECT_EQ(reply.status, 200) << "round " << round << " request " << index;
        }
    }
}

// The cap comes from the options, not from a constant baked into the loop: 9000 bytes of a
// header block that never ends is past an 8 KB cap and is answered with 431.
TEST_F(SmallInputCapTest, RefusesAHeaderBlockPastTheCap) {
    auto socket = connect();
    ASSERT_TRUE(socket.has_value());
    ReplyReader reader(socket->get());

    std::string request = "GET /alpha HTTP/1.1\r\nX-Pad: ";
    request += std::string(9000U - request.size(), 'a');
    // The server hangs up mid-write, so a failed write is an expected outcome here.
    (void)write_all(socket->get(), request);

    const HttpReply reply = reader.read(2000);
    ASSERT_FALSE(reply.eof);
    EXPECT_EQ(reply.status, 431);
    EXPECT_FALSE(reply.keep_alive);
    EXPECT_TRUE(wait_eof(socket->get(), 2000));
}

// A handler is the least trusted code on the reactor thread: it runs behind a catch-all, so a
// throw costs one 500 instead of the whole process, and the answer it starts is paid back in
// the server's in-flight count on every path -- handler, refusal or error alike.
class HttpHandlerFailureTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        (void)server_.route(HttpMethod::GET, "/alpha", [](const HttpRequest&) {
            HttpResponse response;
            response.body = "alpha-body";
            return response;
        });
        (void)server_.route(HttpMethod::GET, "/boom", [](const HttpRequest&) -> HttpResponse {
            throw std::runtime_error("handler gave up");
        });
        (void)server_.route(HttpMethod::GET, "/odd",
                            [](const HttpRequest&) -> HttpResponse { throw 42; });
        ASSERT_TRUE(server_.start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_.stop();
    }

    ~HttpHandlerFailureTest() override = default;

    Expected<FdGuard> connect() { return tinyrpc::connect_tcp("127.0.0.1", server_.port(), 1000); }

    DefaultReactor reactor_;
    HttpServer server_{reactor_};
    std::thread loop_;
};

TEST_F(HttpHandlerFailureTest, Answers500WhenAHandlerThrows) {
    auto socket = connect();
    ASSERT_TRUE(socket.has_value());
    ReplyReader reader(socket->get());
    const std::uint64_t errors_before = server_.error_count();

    ASSERT_TRUE(write_all(socket->get(), "GET /boom HTTP/1.1\r\nHost: localhost\r\n\r\n"));

    const HttpReply reply = reader.read(2000);
    ASSERT_FALSE(reply.eof);
    EXPECT_EQ(reply.status, 500);
    // A handler that failed half way through has state of its own, so this connection is not
    // reused even though the request asked for keep-alive.
    EXPECT_FALSE(reply.keep_alive);
    EXPECT_TRUE(wait_eof(socket->get(), 2000));
    EXPECT_GT(server_.error_count(), errors_before);

    // The throw did not escape into the reactor: the same server still answers.
    auto second = connect();
    ASSERT_TRUE(second.has_value());
    ReplyReader second_reader(second->get());
    ASSERT_TRUE(write_all(second->get(), "GET /alpha HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    EXPECT_EQ(second_reader.read(2000).status, 200);
}

TEST_F(HttpHandlerFailureTest, Answers500WhenAHandlerThrowsSomethingElse) {
    auto socket = connect();
    ASSERT_TRUE(socket.has_value());
    ReplyReader reader(socket->get());

    ASSERT_TRUE(write_all(socket->get(), "GET /odd HTTP/1.1\r\nHost: localhost\r\n\r\n"));

    const HttpReply reply = reader.read(2000);
    ASSERT_FALSE(reply.eof);
    EXPECT_EQ(reply.status, 500);
    EXPECT_FALSE(reply.keep_alive);
    EXPECT_TRUE(wait_eof(socket->get(), 2000));
}

// One decrement per answer, whatever produced it. An answer that was never counted would
// wrap the unsigned total on the way down, and drain() would wait for a reply nobody owes.
TEST_F(HttpHandlerFailureTest, KeepsTheInFlightCountBalancedForEveryAnswer) {
    auto socket = connect();
    ASSERT_TRUE(socket.has_value());
    ReplyReader reader(socket->get());

    const auto answer_to = [&](const std::string& request) {
        EXPECT_TRUE(write_all(socket->get(), request));
        return reader.read(2000).status;
    };
    EXPECT_EQ(answer_to("GET /alpha HTTP/1.1\r\nHost: localhost\r\n\r\n"), 200);
    EXPECT_EQ(answer_to("GET /nowhere HTTP/1.1\r\nHost: localhost\r\n\r\n"), 404);
    EXPECT_EQ(answer_to("POST /alpha HTTP/1.1\r\nHost: localhost\r\n\r\n"), 405);
    EXPECT_EQ(answer_to("OPTIONS * HTTP/1.1\r\nHost: localhost\r\n\r\n"), 200);

    auto doomed = connect();
    ASSERT_TRUE(doomed.has_value());
    ReplyReader doomed_reader(doomed->get());
    ASSERT_TRUE(write_all(doomed->get(), "GET /boom HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    EXPECT_EQ(doomed_reader.read(2000).status, 500);
    EXPECT_TRUE(wait_eof(doomed->get(), 2000));

    EXPECT_EQ(server_.active_requests(), 0U);
}

// A connection leaves the server's live set the moment it ends, not the next time an accept
// happens to run: connection_count() is what drain(), the admin plane and these tests read,
// and a peer that already saw EOF must not still be in it.
bool wait_for_connections(HttpServer& server, std::size_t expected) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
    for (;;) {
        if (server.connection_count() == expected) {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

HttpServer::Options short_idle_options() {
    HttpServer::Options options;
    options.keep_alive_idle_timeout_ms = 150;
    return options;
}

class HttpConnectionRetireTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        register_alpha_route(server_);
        ASSERT_TRUE(server_.start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_.stop();
    }

    ~HttpConnectionRetireTest() override = default;

    Expected<FdGuard> connect() { return tinyrpc::connect_tcp("127.0.0.1", server_.port(), 1000); }

    DefaultReactor reactor_;
    HttpServer server_{reactor_};
    std::thread loop_;
};

class ShortIdleRetireTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        register_alpha_route(server_);
        ASSERT_TRUE(server_.start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_.stop();
    }

    ~ShortIdleRetireTest() override = default;

    Expected<FdGuard> connect() { return tinyrpc::connect_tcp("127.0.0.1", server_.port(), 1000); }

    DefaultReactor reactor_;
    HttpServer server_{reactor_, short_idle_options()};
    std::thread loop_;
};

// No second connection is opened on purpose: reaping that waits for the next accept is the
// behaviour being fixed, and a helper connection would hide it.
TEST_F(HttpConnectionRetireTest, DropsTheCountWhenThePeerHangsUp) {
    auto socket = connect();
    ASSERT_TRUE(socket.has_value());
    ReplyReader reader(socket->get());

    ASSERT_TRUE(write_all(socket->get(),
                          "GET /alpha HTTP/1.1\r\nConnection: close\r\nHost: localhost\r\n\r\n"));
    EXPECT_EQ(reader.read(2000).status, 200);
    EXPECT_TRUE(wait_eof(socket->get(), 2000));

    EXPECT_TRUE(wait_for_connections(server_, 0));
}

TEST_F(HttpConnectionRetireTest, CountsOnlyConnectionsThatAreOpen) {
    auto first = connect();
    auto second = connect();
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(wait_for_connections(server_, 2));

    ReplyReader first_reader(first->get());
    ASSERT_TRUE(write_all(first->get(),
                          "GET /alpha HTTP/1.1\r\nConnection: close\r\nHost: localhost\r\n\r\n"));
    EXPECT_EQ(first_reader.read(2000).status, 200);
    EXPECT_TRUE(wait_eof(first->get(), 2000));
    EXPECT_TRUE(wait_for_connections(server_, 1));

    ReplyReader second_reader(second->get());
    ASSERT_TRUE(write_all(second->get(), "GET /alpha HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    const HttpReply reply = second_reader.read(2000);
    EXPECT_EQ(reply.status, 200);
    EXPECT_TRUE(reply.keep_alive);
}

// The idle timer is the only thing that can end this connection, and it has to leave the
// live set exactly once: a double unregister would deregister whatever reused the number.
TEST_F(ShortIdleRetireTest, ClosesOnceWhenTheIdleTimerFires) {
    auto socket = connect();
    ASSERT_TRUE(socket.has_value());
    ASSERT_TRUE(wait_for_connections(server_, 1));

    EXPECT_TRUE(wait_eof(socket->get(), 2000));
    EXPECT_TRUE(wait_for_connections(server_, 0));

    auto next = connect();
    ASSERT_TRUE(next.has_value());
    ReplyReader reader(next->get());
    ASSERT_TRUE(write_all(next->get(), "GET /alpha HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    EXPECT_EQ(reader.read(2000).status, 200);
}

// Descriptors are reused by the kernel as soon as they close, so a retirement that keeps
// addressing one by number eventually addresses somebody else's socket. Connecting in a
// loop makes the reuse happen for real instead of leaving it as a theory.
TEST_F(HttpConnectionRetireTest, SurvivesAReusedDescriptorAfterManyRetirements) {
    for (int round = 0; round < 32; ++round) {
        auto socket = connect();
        ASSERT_TRUE(socket.has_value()) << "round " << round;
        ReplyReader reader(socket->get());
        ASSERT_TRUE(write_all(
            socket->get(), "GET /alpha HTTP/1.1\r\nConnection: close\r\nHost: localhost\r\n\r\n"))
            << "round " << round;
        ASSERT_EQ(reader.read(2000).status, 200) << "round " << round;
        ASSERT_TRUE(wait_eof(socket->get(), 2000)) << "round " << round;
        ASSERT_TRUE(wait_for_connections(server_, 0)) << "round " << round;
    }
}

class SilentServer {
public:
    explicit SilentServer(std::chrono::milliseconds hold) : hold_(hold) {
        auto listener = tinyrpc::create_tcp_listener("127.0.0.1", 0);
        if (!listener.has_value()) {
            return;
        }
        listener_ = std::move(*listener);
        const auto port = tinyrpc::bound_port(listener_.get());
        port_ = port.has_value() ? port.value() : 0;
    }

    ~SilentServer() { join(); }

    SilentServer(const SilentServer&) = delete;
    SilentServer& operator=(const SilentServer&) = delete;

    std::uint16_t port() const { return port_; }

    void start() {
        thread_ = std::thread([this] {
            if (tinyrpc::wait_socket_ready(listener_.get(), true, false, 3000) <= 0) {
                return;
            }
            auto accepted = tinyrpc::accept_socket(listener_.get());
            if (!accepted.has_value()) {
                return;
            }
            const tinyrpc::NativeSocket fd = accepted->get();
            if (tinyrpc::wait_socket_ready(fd, true, false, 500) > 0) {
                char sink[4096];
                (void)tinyrpc::test::recv_bytes(fd, sink, sizeof(sink), 0);
            }
            std::this_thread::sleep_for(hold_);
        });
    }

    void join() {
        if (thread_.joinable()) {
            thread_.join();
        }
    }

private:
    std::chrono::milliseconds hold_;
    FdGuard listener_;
    std::uint16_t port_ = 0;
    std::thread thread_;
};

TEST(HttpClientTimeoutTest, GivesUpWhenThePeerNeverAnswers) {
    SilentServer server(std::chrono::milliseconds(400));
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 200, 100});
    const auto response = client.get("/");
    server.join();
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::CONNECTION_TIMEOUT);
}

// A reactor driven server with one route, plus raw socket helpers for the client
// side of the exchange.
class HttpLifecycleTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        server_ = std::make_unique<HttpServer>(reactor_);
        (void)server_->route(HttpMethod::GET, "/ok", [](const tinyrpc::http::HttpRequest&) {
            HttpResponse response;
            response.status = codes::OK;
            response.body = "ok";
            return response;
        });
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        if (server_ != nullptr) {
            server_->stop();
        }
    }

    std::string exchange(std::string_view request) {
        auto socket = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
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
            const ssize_t received =
                tinyrpc::test::recv_bytes(socket->get(), chunk, sizeof(chunk), 0);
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

    DefaultReactor reactor_;
    std::unique_ptr<HttpServer> server_;
    std::thread loop_;
};

TEST_F(HttpLifecycleTest, Answers503WhileDraining) {
    server_->drain(std::chrono::milliseconds(50));
    const std::string response = exchange("GET /ok HTTP/1.0\r\n\r\n");
    EXPECT_NE(response.find("503"), std::string::npos);
}

TEST_F(HttpLifecycleTest, ServesTheRouteAfterAKeepAliveRequest) {
    const std::string response = exchange("GET /ok HTTP/1.1\r\n\r\n");
    EXPECT_NE(response.find("200"), std::string::npos);
    EXPECT_NE(response.find("\r\n\r\nok"), std::string::npos);
}

// A body larger than the socket buffer cannot leave in one send(): the server has
// to switch the descriptor to write readiness and finish when the peer drains.
TEST_F(HttpLifecycleTest, FinishesALargeBodyOnceThePeerReads) {
    const std::string payload(1024 * 1024, 'x');
    (void)server_->route(HttpMethod::GET, "/big", [payload](const tinyrpc::http::HttpRequest&) {
        HttpResponse response;
        response.status = codes::OK;
        response.body = payload;
        return response;
    });

    auto socket = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
    ASSERT_TRUE(socket.has_value());
    const std::string request = "GET /big HTTP/1.0\r\n\r\n";
    ASSERT_EQ(tinyrpc::test::send_bytes(socket->get(), request.data(), request.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(request.size()));

    // Leave the peer unread long enough for the server's first send to short-write.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    std::string response;
    char chunk[4096];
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
            if (tinyrpc::test::poll(&pending, 1, 2000) <= 0) {
                break;
            }
            continue;
        }
        break;
    }

    EXPECT_NE(response.find("200"), std::string::npos);
    EXPECT_GE(response.size(), payload.size());
}

// A keep-alive connection that is opened and then left alone has to be closed by
// the idle timer instead of sitting in the connection map forever.
class HttpIdleTimeoutTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        HttpServer::Options options;
        options.keep_alive_idle_timeout_ms = 50;
        options.max_requests_per_connection = 8;
        server_ = std::make_unique<HttpServer>(reactor_, options);
        (void)server_->route(HttpMethod::GET, "/ok", [](const tinyrpc::http::HttpRequest&) {
            HttpResponse response;
            response.status = codes::OK;
            response.body = "ok";
            return response;
        });
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        if (server_ != nullptr) {
            server_->stop();
        }
    }

    DefaultReactor reactor_;
    std::unique_ptr<HttpServer> server_;
    std::thread loop_;
};

TEST_F(HttpIdleTimeoutTest, ClosesAnIdleKeepAliveConnection) {
    auto socket = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
    ASSERT_TRUE(socket.has_value());
    const std::string request = "GET /ok HTTP/1.1\r\n\r\n";
    ASSERT_EQ(tinyrpc::test::send_bytes(socket->get(), request.data(), request.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(request.size()));

    // The descriptor is non-blocking, so every read waits for readiness first.
    // The deadline is a poll budget rather than a clock reading: the case only
    // needs "the server hangs up well before this runs out".
    char chunk[1024];
    std::string response;
    bool closed = false;
    for (int attempt = 0; attempt < 40 && !closed; ++attempt) {
        pollfd pending{};
        pending.fd = socket->get();
        pending.events = POLLIN;
        if (tinyrpc::test::poll(&pending, 1, 50) <= 0) {
            continue;
        }
        const ssize_t received = tinyrpc::test::recv_bytes(socket->get(), chunk, sizeof(chunk), 0);
        if (received > 0) {
            response.append(chunk, static_cast<std::size_t>(received));
            continue;
        }
        if (received == 0) {
            closed = true;
            break;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            break;
        }
    }

    EXPECT_NE(response.find("200"), std::string::npos);
    EXPECT_TRUE(closed);
    // The connection map is cleared before the peer sees EOF, so this is already
    // zero by the time the loop above notices the hang-up.
    EXPECT_EQ(server_->connection_count(), 0U);
}

}  // namespace http_lifecycle_test
