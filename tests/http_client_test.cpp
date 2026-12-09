#include "tinyrpc/http/http_client.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/http/admin_server.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/epoll_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/fd_guard.hpp"

#include <sys/socket.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <unistd.h>

namespace {

using tinyrpc::EpollReactor;
using tinyrpc::ErrorCode;
using tinyrpc::FdGuard;
using tinyrpc::http::AdminServer;
using tinyrpc::http::HttpClient;
using tinyrpc::http::HttpClientOptions;
using tinyrpc::http::HttpMethod;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::HttpServer;
using tinyrpc::metrics::Registry;

// Accepts one connection on a listener owned by the test, then hands the
// accepted descriptor to the supplied handler. Used to synthesize peers that
// refuse to reply, close early or answer with a protocol the client must reject.
class RawPeer {
public:
    RawPeer(FdGuard listener, std::function<void(int fd)> handler)
        : listener_(std::move(listener)), handler_(std::move(handler)) {
        thread_ = std::thread([this] {
            for (;;) {
                auto accepted = tinyrpc::accept_connection(listener_.get());
                if (accepted.has_value()) {
                    handler_(accepted->get());
                    return;
                }
                // The listener is non-blocking: EAGAIN just means the client has
                // not dialed yet, retry instead of bailing out.
                if (errno != EINTR) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            }
        });
    }

    ~RawPeer() {
        if (thread_.joinable()) {
            thread_.join();
        }
    }

private:
    FdGuard listener_;
    std::function<void(int fd)> handler_;
    std::thread thread_;
};

// Creates a loopback listener and returns its ephemeral port alongside the
// guard, so a test can dial the peer right after construction.
static std::uint16_t listen_loopback(FdGuard& listener_out) {
    auto listener = tinyrpc::create_tcp_listener("127.0.0.1", 0);
    EXPECT_TRUE(listener.has_value());
    auto port = tinyrpc::bound_port(listener->get());
    EXPECT_TRUE(port.has_value());
    listener_out = std::move(listener.value());
    return port.value_or(0);
}

void write_raw(int fd, std::string_view data) {
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t sent = ::send(fd, data.data() + offset, data.size() - offset, MSG_NOSIGNAL);
        if (sent <= 0) {
            return;
        }
        offset += static_cast<std::size_t>(sent);
    }
}

// Reactor driven HttpServer with a single /health route.
class HttpClientHttpServerTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        server_.route(HttpMethod::GET, "/health", [](const HttpRequest&) {
            HttpResponse response;
            response.body = "ok";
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

    EpollReactor reactor_;
    HttpServer server_{reactor_};
    std::thread loop_;
};

TEST_F(HttpClientHttpServerTest, GetHealthRoundTrip) {
    HttpClient client("127.0.0.1", server_.port());
    auto response = client.get("/health");
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response->status, 200);
    EXPECT_EQ(response->body, "ok");
    const std::string* content_type = response->header("content-type");
    ASSERT_NE(content_type, nullptr);
    EXPECT_NE(content_type->find("text/plain"), std::string::npos);
}

// Reactor driven AdminServer: exercises the real POST /admin/config route.
class HttpClientAdminTest : public ::testing::Test {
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

    EpollReactor reactor_;
    Registry registry_;
    AdminServer admin_{reactor_, registry_};
    std::thread loop_;
};

TEST_F(HttpClientAdminTest, PostAppliesConfigAndGetReadsItBack) {
    HttpClient client("127.0.0.1", admin_.port());

    const std::string body = "{\"rate_limiter.burst\":16}";
    auto posted = client.post("/admin/config", body, "application/json");
    ASSERT_TRUE(posted.has_value()) << std::string(tinyrpc::to_string(posted.error()));
    EXPECT_EQ(posted->status, 200);
    EXPECT_NE(posted->body.find("\"version\":1"), std::string::npos);
    EXPECT_EQ(admin_.version(), 1U);

    auto fetched = client.get("/admin/config");
    ASSERT_TRUE(fetched.has_value()) << std::string(tinyrpc::to_string(fetched.error()));
    EXPECT_EQ(fetched->status, 200);
    EXPECT_NE(fetched->body.find("\"rate_limiter.burst\":16"), std::string::npos);
}

TEST_F(HttpClientAdminTest, GetHealth) {
    HttpClient client("127.0.0.1", admin_.port());
    auto response = client.get("/health");
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response->status, 200);
    EXPECT_EQ(response->body, "ok");
}

TEST_F(HttpClientAdminTest, UnknownRouteIs404) {
    HttpClient client("127.0.0.1", admin_.port());
    auto response = client.get("/no-such-route");
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response->status, 404);
    EXPECT_EQ(response->body, "Not Found");
}

TEST(HttpClientConnectionTest, RefusedConnectionIsClassified) {
    // Bind an ephemeral port, close the listener, then dial it: the kernel
    // answers RST and connect() reports ECONNREFUSED.
    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    listener.reset();

    HttpClient client("127.0.0.1", port);
    auto response = client.get("/health");
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::HTTP_CONNECTION_REFUSED);
}

TEST(HttpClientConnectionTest, InvalidAddressIsClassified) {
    HttpClient client("999.999.1.1", 80);
    auto response = client.get("/health");
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::ADDRESS_INVALID);
}

TEST(HttpClientConnectionTest, SilentPeerTimesOutOnRead) {
    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    RawPeer peer(std::move(listener), [](int fd) {
        ::sleep(1);  // accepted but never answers; the client must time out
        ::close(fd);
    });

    HttpClientOptions options;
    options.read_timeout_ms = 150;
    HttpClient client("127.0.0.1", port, options);
    auto response = client.get("/health");
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::CONNECTION_TIMEOUT);
}

TEST(HttpClientConnectionTest, PeerClosedEarlyIsPartialResponse) {
    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    RawPeer peer(std::move(listener), [](int fd) { ::close(fd); });

    HttpClient client("127.0.0.1", port);
    auto response = client.get("/health");
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::HTTP_PARTIAL_RESPONSE);
}

TEST(HttpClientConnectionTest, RejectsChunkedResponse) {
    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    RawPeer peer(std::move(listener), [](int fd) {
        write_raw(fd,
                  "HTTP/1.1 200 OK\r\n"
                  "Content-Type: text/plain\r\n"
                  "Transfer-Encoding: chunked\r\n"
                  "\r\n"
                  "5\r\nhello\r\n0\r\n\r\n");
        ::sleep(1);
        ::close(fd);
    });

    HttpClient client("127.0.0.1", port);
    auto response = client.get("/health");
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::HTTP_PROTOCOL_UNSUPPORTED);
}

TEST(HttpClientConnectionTest, RejectsUpgradeResponse) {
    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    RawPeer peer(std::move(listener), [](int fd) {
        write_raw(fd,
                  "HTTP/1.1 101 Switching Protocols\r\n"
                  "Upgrade: websocket\r\n"
                  "Connection: Upgrade\r\n"
                  "\r\n");
        ::sleep(1);
        ::close(fd);
    });

    HttpClient client("127.0.0.1", port);
    auto response = client.get("/health");
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::HTTP_PROTOCOL_UNSUPPORTED);
}

}  // namespace
