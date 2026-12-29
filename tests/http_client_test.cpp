#include "tinyrpc/http/http_client.hpp"
#include "test_socket_compat.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/http/admin_server.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/trace/context.hpp"
#include "tinyrpc/util/fd_guard.hpp"

#include <gtest/gtest.h>
#include <cerrno>  // IWYU pragma: keep
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::FdGuard;
using tinyrpc::http::AdminServer;
using tinyrpc::http::HttpClient;
using tinyrpc::http::HttpClientOptions;
namespace codes = tinyrpc::http::codes;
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
    RawPeer(FdGuard listener, std::function<void(tinyrpc::NativeSocket fd)> handler)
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
    std::function<void(tinyrpc::NativeSocket fd)> handler_;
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

void write_raw(tinyrpc::NativeSocket fd, std::string_view data) {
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
                return;
            }
            continue;
        }
        return;
    }
}

// Reads one request head from a peer socket. accept_connection() hands out a non-blocking
// descriptor, so an empty read is "nothing here yet" rather than the end of the request: wait
// for readability and read again. A head that never completes comes back short, and the
// assertion that follows is where that has to show up -- the peer does not guess at it here.
std::string read_request_head(tinyrpc::NativeSocket fd) {
    std::string received;
    char chunk[512];
    while (received.find("\r\n\r\n") == std::string::npos) {
        pollfd pending{};
        pending.fd = fd;
        pending.events = POLLIN;
        if (tinyrpc::test::poll(&pending, 1, 1000) <= 0) {
            return received;
        }
        const std::ptrdiff_t got = tinyrpc::test::recv_bytes(fd, chunk, sizeof(chunk), 0);
        if (got > 0) {
            received.append(chunk, static_cast<std::size_t>(got));
            continue;
        }
        if (got < 0 && errno == EINTR) {
            continue;
        }
        // EOF or a real error: whatever arrived is the head, complete or not.
        return received;
    }
    return received;
}

// Reactor driven HttpServer with a single /health route.
class HttpClientHttpServerTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        (void)server_.route(HttpMethod::GET, "/health", [](const HttpRequest&) {
            HttpResponse response;
            response.body = "ok";
            return response;
        });
        // One route per standard method, echoing which method arrived and how many
        // body bytes it carried, so a convenience entry point that writes the wrong
        // request line cannot pass by reaching the wrong handler.
        const HttpMethod echo_methods[] = {HttpMethod::GET, HttpMethod::POST,
                                           HttpMethod::PUT, HttpMethod::PATCH,
                                           HttpMethod::DEL, HttpMethod::OPTIONS};
        for (const HttpMethod& method : echo_methods) {
            (void)server_.route(method, "/echo", [](const HttpRequest& request) {
                HttpResponse response;
                response.body =
                    std::string(request.method.token) + ":" + std::to_string(request.body.size());
                return response;
            });
        }
        // Registered on the asterisk-form target: `OPTIONS *` is not a path lookup.
        (void)server_.route(HttpMethod::OPTIONS, "*", [](const HttpRequest&) {
            HttpResponse response;
            response.body = "asterisk";
            return response;
        });
        (void)server_.route(HttpMethod::HEAD, "/echo-head", [](const HttpRequest&) {
            HttpResponse response;
            response.status = codes::OK;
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

    DefaultReactor reactor_;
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

// Every standard method has an entry point, and each one puts its own token on the
// request line: the echo route answers with `<METHOD>:<body bytes>`.
TEST_F(HttpClientHttpServerTest, CoversEveryStandardMethod) {
    HttpClient client("127.0.0.1", server_.port());

    const auto head_response = client.head("/echo-head");
    ASSERT_TRUE(head_response.has_value()) << tinyrpc::to_string(head_response.error());
    EXPECT_EQ(head_response->status, 200);

    const auto get_response = client.get("/echo");
    ASSERT_TRUE(get_response.has_value()) << tinyrpc::to_string(get_response.error());
    EXPECT_EQ(get_response->body, "GET:0");

    const auto post_response = client.post("/echo", "p");
    ASSERT_TRUE(post_response.has_value()) << tinyrpc::to_string(post_response.error());
    EXPECT_EQ(post_response->body, "POST:1");

    const auto put_response = client.put("/echo", "abc");
    ASSERT_TRUE(put_response.has_value()) << tinyrpc::to_string(put_response.error());
    EXPECT_EQ(put_response->body, "PUT:3");

    const auto patch_response = client.patch("/echo", "ab");
    ASSERT_TRUE(patch_response.has_value()) << tinyrpc::to_string(patch_response.error());
    EXPECT_EQ(patch_response->body, "PATCH:2");

    const auto delete_response = client.del("/echo");
    ASSERT_TRUE(delete_response.has_value()) << tinyrpc::to_string(delete_response.error());
    EXPECT_EQ(delete_response->body, "DELETE:0");

    const auto options_response = client.options("/echo");
    ASSERT_TRUE(options_response.has_value()) << tinyrpc::to_string(options_response.error());
    EXPECT_EQ(options_response->body, "OPTIONS:0");
}

// The asterisk-form reaches a route registered on `*`, which is what makes the client's
// OPTIONS * usable against a server rather than just spellable.
TEST_F(HttpClientHttpServerTest, ReachesAnAsteriskRoute) {
    HttpClient client("127.0.0.1", server_.port());
    const auto response = client.options("*");
    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->status, 200);
    EXPECT_EQ(response->body, "asterisk");
}

// Two requests, one dial: that is what keep-alive buys, and the counter is how a test
// tells the second request apart from "it reconnected and worked anyway".
TEST_F(HttpClientHttpServerTest, ReusesTheConnectionWhenThePeerAgrees) {
    HttpClient client("127.0.0.1", server_.port());
    ASSERT_TRUE(client.get("/health").has_value());
    ASSERT_TRUE(client.get("/health").has_value());
    EXPECT_EQ(client.reused_request_count(), 1U);
}

// The opt-out still holds: with reuse disabled in the options the client says close and
// dials for every request.
TEST_F(HttpClientHttpServerTest, DialsAgainWhenKeepAliveIsOff) {
    HttpClientOptions options;
    options.keep_alive_enabled = false;
    HttpClient client("127.0.0.1", server_.port(), options);
    ASSERT_TRUE(client.get("/health").has_value());
    ASSERT_TRUE(client.get("/health").has_value());
    EXPECT_EQ(client.reused_request_count(), 0U);
}

// A name is resolved before the dial, and the answers are tried in order, so a client
// configured with a service name works against a listener on one of its addresses.
TEST_F(HttpClientHttpServerTest, ResolvesANameBeforeDialling) {
    // `localhost` answers with two addresses on some platforms (::1 before 127.0.0.1 on Windows),
    // and an answer nothing listens on costs the platform's own refusal before the next one is
    // tried: about two seconds on Windows, at once on Linux. The budget has to hold both answers.
    HttpClientOptions options;
    options.connect_timeout_ms = 8000;
    HttpClient client("localhost", server_.port(), options);
    auto response = client.get("/health");
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response->status, 200);
    EXPECT_EQ(response->body, "ok");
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

    DefaultReactor reactor_;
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

#if defined(TINYRPC_IO_IOCP) || defined(__CYGWIN__)
    // Windows (and Cygwin over Winsock) keeps retrying a refused loopback SYN for
    // about two seconds before reporting the refusal, so the default one second
    // timeout races it.
    HttpClient client("127.0.0.1", port, HttpClientOptions{5000, 5000, 5000});
#else
    HttpClient client("127.0.0.1", port);
#endif
    auto response = client.get("/health");
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::HTTP_CONNECTION_REFUSED);
}

// A host that is not a dialable literal is now treated as a name, so a typo lands on the
// resolver's answer rather than on the address parser's: NOT_FOUND says "no such name",
// which is a fact about the table, not about a socket that refused us.
TEST(HttpClientConnectionTest, InvalidAddressIsClassified) {
    // Resolution is inside the connect budget, and a resolver with search domains configured can
    // take a couple of seconds to answer "no such name". The budget is widened so the case is
    // about the class of the answer, not about how fast this machine's resolver is.
    HttpClientOptions options;
    options.connect_timeout_ms = 10000;
    HttpClient client("999.999.1.1", 80, options);
    auto response = client.get("/health");
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::NOT_FOUND);
}

TEST(HttpClientConnectionTest, SilentPeerTimesOutOnRead) {
    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    RawPeer peer(std::move(listener), [](tinyrpc::NativeSocket fd) {
        std::this_thread::sleep_for(
            std::chrono::seconds(1));  // accepted but never answers; the client must time out
        tinyrpc::close_native_socket(fd);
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
    RawPeer peer(std::move(listener),
                 [](tinyrpc::NativeSocket fd) { tinyrpc::close_native_socket(fd); });

    HttpClient client("127.0.0.1", port);
    auto response = client.get("/health");
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::HTTP_PARTIAL_RESPONSE);
}

// Chunked is the one transfer coding this client decodes: a gateway that streams a
// response without knowing its length is the common case, and refusing it made the client
// unusable behind one.
TEST(HttpClientConnectionTest, DecodesChunkedResponse) {
    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    RawPeer peer(std::move(listener), [](tinyrpc::NativeSocket fd) {
        write_raw(fd,
                  "HTTP/1.1 200 OK\r\n"
                  "Content-Type: text/plain\r\n"
                  "Transfer-Encoding: chunked\r\n"
                  "\r\n"
                  "5\r\nhello\r\n"
                  "6\r\n world\r\n"
                  "0\r\n"
                  "X-Trailer: value\r\n"
                  "\r\n");
        std::this_thread::sleep_for(std::chrono::seconds(1));
        tinyrpc::close_native_socket(fd);
    });

    HttpClient client("127.0.0.1", port);
    auto response = client.get("/health");
    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->status, 200);
    EXPECT_EQ(response->body, "hello world");
}

TEST(HttpClientConnectionTest, RejectsAMalformedChunkedBody) {
    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    RawPeer peer(std::move(listener), [](tinyrpc::NativeSocket fd) {
        write_raw(fd,
                  "HTTP/1.1 200 OK\r\n"
                  "Transfer-Encoding: chunked\r\n"
                  "\r\n"
                  "zz\r\nhello\r\n0\r\n\r\n");
        std::this_thread::sleep_for(std::chrono::seconds(1));
        tinyrpc::close_native_socket(fd);
    });

    HttpClient client("127.0.0.1", port);
    auto response = client.get("/health");
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::HTTP_MALFORMED_RESPONSE);
}

TEST(HttpClientConnectionTest, RejectsUpgradeResponse) {
    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    RawPeer peer(std::move(listener), [](tinyrpc::NativeSocket fd) {
        write_raw(fd,
                  "HTTP/1.1 101 Switching Protocols\r\n"
                  "Upgrade: websocket\r\n"
                  "Connection: Upgrade\r\n"
                  "\r\n");
        std::this_thread::sleep_for(std::chrono::seconds(1));
        tinyrpc::close_native_socket(fd);
    });

    HttpClient client("127.0.0.1", port);
    auto response = client.get("/health");
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::HTTP_PROTOCOL_UNSUPPORTED);
}

// The HTTP/1 half of the propagation: a caller that scoped a context expects it on the
// request this client writes, without passing it into the call.
TEST(HttpClientTraceTest, WritesTheAmbientTraceParentOnTheRequest) {
    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    std::string head;
    auto peer = std::make_unique<RawPeer>(std::move(listener), [&head](tinyrpc::NativeSocket fd) {
        head = read_request_head(fd);
        write_raw(fd, "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
        tinyrpc::close_native_socket(fd);
    });

    tinyrpc::trace::TraceParent parent;
    parent.trace_id = tinyrpc::codec::TraceId{0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11,
                                              0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19};
    parent.span_id = 0x0102030405060708ULL;
    parent.sampled = true;
    parent.tracestate = "vendor=value";

    HttpClient client("127.0.0.1", port);
    {
        tinyrpc::trace::ScopedTraceParent scope{parent};
        auto response = client.get("/health");
        ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    }
    // Joins the peer before the bytes it captured are read: the answer only orders the socket
    // writes, not the string the peer thread assigned them to.
    peer.reset();

    EXPECT_NE(head.find("traceparent: 00-0a0b0c0d0e0f10111213141516171819-0102030405060708-01"),
              std::string::npos)
        << head;
    EXPECT_NE(head.find("tracestate: vendor=value"), std::string::npos) << head;
}

TEST(HttpClientTraceTest, AHeaderTheCallerSetBeatsTheAmbientOne) {
    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    std::string head;
    auto peer = std::make_unique<RawPeer>(std::move(listener), [&head](tinyrpc::NativeSocket fd) {
        head = read_request_head(fd);
        write_raw(fd, "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
        tinyrpc::close_native_socket(fd);
    });

    tinyrpc::trace::TraceParent parent;
    parent.trace_id = tinyrpc::codec::TraceId{0x01};
    parent.span_id = 0x0202ULL;

    HttpClient client("127.0.0.1", port);
    client.set_header("traceparent", "00-11111111111111111111111111111111-2222222222222222-00");
    {
        tinyrpc::trace::ScopedTraceParent scope{parent};
        auto response = client.get("/health");
        ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    }
    peer.reset();

    // One value, the caller's: two traceparent headers on one request is a context a
    // receiver is entitled to discard.
    EXPECT_NE(head.find("traceparent: 00-11111111111111111111111111111111-2222222222222222-00"),
              std::string::npos)
        << head;
    EXPECT_EQ(head.find("00-01000000000000000000000000000000"), std::string::npos) << head;
}

}  // namespace

// ---- merged from tests/http_protocol_edge_test.cpp ----
// Wire-level edge cases for the HTTP client and server: responses the client
// has to reject, and requests the server has to answer with a 4xx instead of
// trusting the peer.

namespace http_protocol_edge_test {

using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::FdGuard;
using tinyrpc::http::HttpClient;
using tinyrpc::http::HttpClientOptions;
using tinyrpc::http::HttpMethod;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::HttpServer;

// Listens on an ephemeral port, swallows whatever the client sends and then
// replies with a fixed byte script. `hold_open` keeps the socket around after
// the script so the client sees backpressure instead of an early EOF.
class ScriptedServer {
public:
    explicit ScriptedServer(std::string reply, bool hold_open = false)
        : replies_{std::move(reply)}, hold_open_(hold_open) {
        open_listener();
    }

    // One scripted reply per exchange, in order, for a client that follows redirects on
    // the socket it already has.
    explicit ScriptedServer(std::vector<std::string> replies, bool hold_open = false)
        : replies_(std::move(replies)), hold_open_(hold_open) {
        open_listener();
    }

    ~ScriptedServer() { join(); }

    ScriptedServer(const ScriptedServer&) = delete;
    ScriptedServer& operator=(const ScriptedServer&) = delete;

    std::uint16_t port() const { return port_; }

    // Every byte the client sent across the exchanges this script served, kept so a
    // test can assert the request lines instead of trusting the code under test to
    // describe itself. Safe to read after join().
    const std::string& request() const { return request_; }

    void start() {
        if (!tinyrpc::is_valid_native_socket(listener_.get())) {
            return;
        }
        thread_ = std::thread([this] { serve(); });
    }

    void join() {
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    // A reply that has to name the bound port can only be written after construction, and
    // only before start().
    void set_replies(std::vector<std::string> replies) { replies_ = std::move(replies); }

private:
    void open_listener() {
        auto listener = tinyrpc::create_tcp_listener("127.0.0.1", 0);
        if (!listener.has_value()) {
            return;
        }
        listener_ = std::move(*listener);
        const auto port = tinyrpc::bound_port(listener_.get());
        port_ = port.has_value() ? port.value() : 0;
    }

    // The listener is non-blocking, so accept goes through poll and retries the
    // transient errors instead of treating EAGAIN as a closed listener.
    tinyrpc::NativeSocket accept_client() {
        // A hundred rounds of 20 ms: the bound is a retry budget, not a clock
        // reading, so the case needs no timing facility of its own.
        for (int attempt = 0; attempt < 100; ++attempt) {
            if (tinyrpc::wait_socket_ready(listener_.get(), true, false, 20) <= 0) {
                continue;
            }
            auto accepted = tinyrpc::accept_socket(listener_.get());
            if (accepted.has_value()) {
                return accepted->release();
            }
        }
        return tinyrpc::INVALID_NATIVE_SOCKET;
    }

    void serve() {
        const tinyrpc::NativeSocket fd = accept_client();
        if (!tinyrpc::is_valid_native_socket(fd)) {
            return;
        }
        for (const std::string& reply : replies_) {
            if (tinyrpc::wait_socket_ready(fd, true, false, 1000) <= 0) {
                break;
            }
            char sink[4096];
            const ssize_t received = tinyrpc::test::recv_bytes(fd, sink, sizeof(sink), 0);
            if (received <= 0) {
                break;
            }
            request_.append(sink, static_cast<std::size_t>(received));
            std::size_t offset = 0;
            while (offset < reply.size()) {
                const ssize_t sent =
                    tinyrpc::test::send_bytes(fd, reply.data() + offset, reply.size() - offset,
                                              tinyrpc::SEND_NO_SIGNAL_FLAGS);
                if (sent <= 0) {
                    tinyrpc::test::shutdown_both(fd);
                    tinyrpc::close_native_socket(fd);
                    return;
                }
                offset += static_cast<std::size_t>(sent);
            }
        }
        if (hold_open_) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        tinyrpc::test::shutdown_both(fd);
        tinyrpc::close_native_socket(fd);
    }

    std::vector<std::string> replies_;
    std::string request_;
    bool hold_open_ = false;
    FdGuard listener_;
    std::uint16_t port_ = 0;
    std::thread thread_;
};

// A 3xx that names a destination is followed, and the method is rewritten the way the
// status asks: 303 always to GET, 301/302 for POST, 307/308 never.
TEST(HttpClientRedirectTest, FollowsA302AndDropsTheBody) {
    ScriptedServer server(std::vector<std::string>{
        "HTTP/1.1 302 Found\r\nLocation: /next\r\nContent-Length: 0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok"});
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 500, 500});
    const auto response = client.post("/start", "payload", "text/plain");
    server.join();

    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->status, 200);
    EXPECT_EQ(response->body, "ok");

    const std::string& sent = server.request();
    EXPECT_NE(sent.find("POST /start HTTP/1.1\r\n"), std::string::npos);
    EXPECT_NE(sent.find("GET /next HTTP/1.1\r\n"), std::string::npos);
    // The body went out once: the follow is a GET, so it carries none.
    EXPECT_EQ(sent.find("payload"), sent.rfind("payload"));
}

TEST(HttpClientRedirectTest, ReplaysA307WithItsBody) {
    ScriptedServer server(std::vector<std::string>{
        "HTTP/1.1 307 Temporary Redirect\r\nLocation: /next\r\nContent-Length: 0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok"});
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 500, 500});
    const auto response = client.post("/start", "payload", "text/plain");
    server.join();

    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    const std::string& sent = server.request();
    EXPECT_NE(sent.find("POST /next HTTP/1.1\r\n"), std::string::npos);
    // Replayed verbatim: the body appears on both requests.
    EXPECT_NE(sent.find("payload"), sent.rfind("payload"));
}

TEST(HttpClientRedirectTest, Turns303IntoAGetForPut) {
    ScriptedServer server(std::vector<std::string>{
        "HTTP/1.1 303 See Other\r\nLocation: /done\r\nContent-Length: 0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok"});
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 500, 500});
    const auto response = client.put("/start", "payload", "text/plain");
    server.join();

    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    const std::string& sent = server.request();
    EXPECT_NE(sent.find("GET /done HTTP/1.1\r\n"), std::string::npos);
    EXPECT_EQ(sent.find("payload"), sent.rfind("payload"));
}

TEST(HttpClientRedirectTest, FollowsAnAbsoluteLocationOnTheSameAuthority) {
    ScriptedServer server(std::vector<std::string>{});
    const std::uint16_t port = server.port();
    server.set_replies(std::vector<std::string>{
        "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:" + std::to_string(port) +
            "/next\r\nContent-Length: 0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok"});
    server.start();
    HttpClient client("127.0.0.1", port, HttpClientOptions{200, 500, 500});
    const auto response = client.get("/start");
    server.join();

    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->body, "ok");
}

TEST(HttpClientRedirectTest, StopsWhenTheChainRevisitsATarget) {
    ScriptedServer server(std::vector<std::string>{
        "HTTP/1.1 302 Found\r\nLocation: /loop\r\nContent-Length: 0\r\n\r\n"});
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 500, 500});
    const auto response = client.get("/loop");
    server.join();
    EXPECT_EQ(response.error(), ErrorCode::HTTP_TOO_MANY_REDIRECTS);
}

TEST(HttpClientRedirectTest, StopsAtTheRedirectBudget) {
    ScriptedServer server(std::vector<std::string>{
        "HTTP/1.1 302 Found\r\nLocation: /b\r\nContent-Length: 0\r\n\r\n",
        "HTTP/1.1 302 Found\r\nLocation: /c\r\nContent-Length: 0\r\n\r\n",
        "HTTP/1.1 302 Found\r\nLocation: /d\r\nContent-Length: 0\r\n\r\n"});
    server.start();
    HttpClientOptions options{200, 500, 500};
    options.max_redirects = 2;
    HttpClient client("127.0.0.1", server.port(), options);
    const auto response = client.get("/a");
    server.join();
    EXPECT_EQ(response.error(), ErrorCode::HTTP_TOO_MANY_REDIRECTS);
}

TEST(HttpClientRedirectTest, RefusesARedirectToAnotherAuthority) {
    ScriptedServer server(std::vector<std::string>{
        "HTTP/1.1 302 Found\r\nLocation: http://example.com/next\r\nContent-Length: 0\r\n\r\n"});
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 500, 500});
    const auto response = client.get("/start");
    server.join();
    EXPECT_EQ(response.error(), ErrorCode::HTTP_REDIRECT_CROSS_ORIGIN);
}

TEST(HttpClientRedirectTest, HandsTheRedirectBackWhenFollowingIsOff) {
    ScriptedServer server(std::vector<std::string>{
        "HTTP/1.1 302 Found\r\nLocation: /next\r\nContent-Length: 0\r\n\r\n"});
    server.start();
    HttpClientOptions options{200, 500, 500};
    options.follow_redirects = false;
    HttpClient client("127.0.0.1", server.port(), options);
    const auto response = client.get("/start");
    server.join();

    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->status, 302);
    const std::string* location = response->header("location");
    ASSERT_NE(location, nullptr);
    EXPECT_EQ(*location, "/next");
}

// One request against a scripted peer, returning the error the client reported.
ErrorCode failure_of(ScriptedServer& server) {
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 500, 500});
    const auto result = client.get("/");
    server.join();
    if (result.has_value()) {
        return ErrorCode::OK;
    }
    return result.error();
}

TEST(HttpConnectErrnoTest, ClassifiesEveryConnectErrno) {
    using tinyrpc::http::detail::classify_connect_errno;
#if defined(TINYRPC_IO_WINSOCK)
    EXPECT_EQ(classify_connect_errno(WSAECONNREFUSED), ErrorCode::HTTP_CONNECTION_REFUSED);
    EXPECT_EQ(classify_connect_errno(WSAETIMEDOUT), ErrorCode::CONNECTION_TIMEOUT);
    EXPECT_EQ(classify_connect_errno(WSAEHOSTUNREACH), ErrorCode::ADDRESS_INVALID);
    EXPECT_EQ(classify_connect_errno(WSAENETUNREACH), ErrorCode::ADDRESS_INVALID);
    EXPECT_EQ(classify_connect_errno(WSAEADDRNOTAVAIL), ErrorCode::ADDRESS_INVALID);
    EXPECT_EQ(classify_connect_errno(WSAEHOSTDOWN), ErrorCode::ADDRESS_INVALID);
    EXPECT_EQ(classify_connect_errno(WSAENETDOWN), ErrorCode::ADDRESS_INVALID);
    EXPECT_EQ(classify_connect_errno(WSAEACCES), ErrorCode::ADDRESS_INVALID);
    EXPECT_EQ(classify_connect_errno(WSAENOTSOCK), ErrorCode::SOCKET_IO_ERROR);
#else
    EXPECT_EQ(classify_connect_errno(ECONNREFUSED), ErrorCode::HTTP_CONNECTION_REFUSED);
    EXPECT_EQ(classify_connect_errno(ETIMEDOUT), ErrorCode::CONNECTION_TIMEOUT);
    EXPECT_EQ(classify_connect_errno(EHOSTUNREACH), ErrorCode::ADDRESS_INVALID);
    EXPECT_EQ(classify_connect_errno(ENETUNREACH), ErrorCode::ADDRESS_INVALID);
    EXPECT_EQ(classify_connect_errno(EADDRNOTAVAIL), ErrorCode::ADDRESS_INVALID);
    EXPECT_EQ(classify_connect_errno(EHOSTDOWN), ErrorCode::ADDRESS_INVALID);
    EXPECT_EQ(classify_connect_errno(ENETDOWN), ErrorCode::ADDRESS_INVALID);
    EXPECT_EQ(classify_connect_errno(EACCES), ErrorCode::ADDRESS_INVALID);
    EXPECT_EQ(classify_connect_errno(EPERM), ErrorCode::ADDRESS_INVALID);
    EXPECT_EQ(classify_connect_errno(EBADF), ErrorCode::SOCKET_IO_ERROR);
#endif
}

TEST(HttpClientEdgeTest, RejectsTargetsThatFitNoForm) {
    HttpClient client("127.0.0.1", 1);
    EXPECT_EQ(client.get("metrics").error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(client.get("").error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(client.get("example.com").error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(client.get("http://").error(), ErrorCode::INVALID_ARGUMENT);
}

TEST(HttpClientEdgeTest, RejectsAResponseHeaderThatIsNotAToken) {
    ScriptedServer server("HTTP/1.1 200 OK\r\nBad Name: 1\r\nContent-Length: 0\r\n\r\n");
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 500, 500});
    const auto response = client.get("/");
    server.join();
    EXPECT_EQ(response.error(), ErrorCode::HTTP_MALFORMED_RESPONSE);
}

TEST(HttpClientEdgeTest, RejectsAResponseHeadAboveTheConfiguredLimit) {
    std::string reply = "HTTP/1.1 200 OK\r\nX-Pad: ";
    reply += std::string(200, 'a');
    reply += "\r\nContent-Length: 0\r\n\r\n";
    ScriptedServer server(reply);
    server.start();

    HttpClientOptions options;
    options.limits.max_header_size = 64;
    HttpClient client("127.0.0.1", server.port(), options);
    const auto response = client.get("/");
    server.join();
    EXPECT_EQ(response.error(), ErrorCode::HTTP_HEADER_TOO_LARGE);
}

TEST(HttpClientEdgeTest, SendsTheAsteriskFormForOptions) {
    ScriptedServer server("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 500, 500});
    const auto response = client.options("*");
    server.join();
    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(server.request().find("OPTIONS * HTTP/1.1\r\n"), 0U);
}

TEST(HttpClientEdgeTest, ReportsConnectionRefused) {
    std::uint16_t port = 0;
    {
        auto listener = tinyrpc::create_tcp_listener("127.0.0.1", 0);
        ASSERT_TRUE(listener.has_value());
        const auto bound = tinyrpc::bound_port(listener->get());
        ASSERT_TRUE(bound.has_value());
        port = bound.value();
    }
#if defined(TINYRPC_IO_IOCP) || defined(__CYGWIN__)
    HttpClient client("127.0.0.1", port, HttpClientOptions{5000, 200, 200});
#else
    HttpClient client("127.0.0.1", port, HttpClientOptions{200, 200, 200});
#endif
    EXPECT_EQ(client.get("/").error(), ErrorCode::HTTP_CONNECTION_REFUSED);
}

TEST(HttpClientEdgeTest, ReplacesRepeatedCustomHeaders) {
    ScriptedServer server("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 500, 500});
    client.set_header("User-Agent", "first");
    client.set_header("user-agent", "second");
    const auto response = client.get("/");
    server.join();
    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->status, 200);
    EXPECT_EQ(response->body, "ok");
    // A header the peer did not send is reported as absent.
    EXPECT_EQ(response->header("x-missing"), nullptr);
}

// A body whose length the caller does not have to know: the head names the framing and the
// bytes carry it. The framing is the same writer the server decodes with, so this also checks
// the two halves agree on where a chunk ends.
TEST(HttpClientRequestTest, UploadsABodyChunkedWhenAsked) {
    ScriptedServer server("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
    server.start();
    HttpClientOptions options{200, 500, 500};
    options.chunked_upload = true;
    HttpClient client("127.0.0.1", server.port(), options);
    const auto response = client.post("/", "hello", "text/plain");
    server.join();

    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    const std::string& sent = server.request();
    EXPECT_NE(sent.find("Transfer-Encoding: chunked\r\n"), std::string::npos) << sent;
    EXPECT_EQ(sent.find("Content-Length"), std::string::npos)
        << "a chunked upload that also named a length would be two framings at once: " << sent;
    EXPECT_NE(sent.find("\r\n\r\n5\r\nhello\r\n0\r\n\r\n"), std::string::npos) << sent;
}

// The trailers are part of the answer, not decoration: a digest cannot be checked by a caller
// that never sees it.
TEST(HttpClientResponseTest, ExposesTheTrailersOfAChunkedAnswer) {
    ScriptedServer server(
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
        "5\r\nhello\r\n0\r\nDigest: sha-256=abc\r\n\r\n");
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 500, 500});
    const auto response = client.get("/");
    server.join();

    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->body, "hello");
    ASSERT_EQ(response->trailers.size(), 1U);
    EXPECT_EQ(response->trailers[0].first, "Digest");
    EXPECT_EQ(response->trailers[0].second, "sha-256=abc");
}

TEST(HttpClientResponseTest, RejectsMalformedStatusLines) {
    {
        ScriptedServer server("HTTP/1.1\r\n\r\n");
        EXPECT_EQ(failure_of(server), ErrorCode::HTTP_MALFORMED_RESPONSE);
    }
    {
        ScriptedServer server("HTTP/1.1 200\r\n\r\n");
        EXPECT_EQ(failure_of(server), ErrorCode::HTTP_MALFORMED_RESPONSE);
    }
    {
        ScriptedServer server("HTTP/2 200 OK\r\n\r\n");
        EXPECT_EQ(failure_of(server), ErrorCode::HTTP_MALFORMED_RESPONSE);
    }
    {
        ScriptedServer server("HTTP/1.1 20 OK\r\n\r\n");
        EXPECT_EQ(failure_of(server), ErrorCode::HTTP_MALFORMED_RESPONSE);
    }
    {
        ScriptedServer server("HTTP/1.1 2A0 OK\r\n\r\n");
        EXPECT_EQ(failure_of(server), ErrorCode::HTTP_MALFORMED_RESPONSE);
    }
    {
        ScriptedServer server("HTTP/1.1 999 OK\r\nContent-Length: 0\r\n\r\n");
        EXPECT_EQ(failure_of(server), ErrorCode::OK);
    }
}

TEST(HttpClientResponseTest, RejectsMalformedHeaders) {
    {
        ScriptedServer server("HTTP/1.1 200 OK\r\nNoColon\r\n\r\n");
        EXPECT_EQ(failure_of(server), ErrorCode::HTTP_MALFORMED_RESPONSE);
    }
    {
        ScriptedServer server("HTTP/1.1 200 OK\r\n: empty-name\r\n\r\n");
        EXPECT_EQ(failure_of(server), ErrorCode::HTTP_MALFORMED_RESPONSE);
    }
}

TEST(HttpClientResponseTest, RejectsContentLengthMismatches) {
    {
        ScriptedServer server("HTTP/1.1 200 OK\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\nx");
        EXPECT_EQ(failure_of(server), ErrorCode::HTTP_MALFORMED_RESPONSE);
    }
    {
        ScriptedServer server("HTTP/1.1 200 OK\r\nContent-Length: 1x\r\n\r\nx");
        EXPECT_EQ(failure_of(server), ErrorCode::HTTP_MALFORMED_RESPONSE);
    }
    {
        ScriptedServer server("HTTP/1.1 200 OK\r\nContent-Length: 999999999\r\n\r\n");
        EXPECT_EQ(failure_of(server), ErrorCode::HTTP_BODY_TOO_LARGE);
    }
}

TEST(HttpClientResponseTest, RejectsTooManyHeaders) {
    std::string reply = "HTTP/1.1 200 OK\r\n";
    for (int index = 0; index < 80; ++index) {
        reply += "X-Pad: 1\r\n";
    }
    reply += "\r\n";
    ScriptedServer server(reply);
    EXPECT_EQ(failure_of(server), ErrorCode::HTTP_TOO_MANY_HEADERS);
}

TEST(HttpClientResponseTest, RejectsOversizedHeaderBlocks) {
    ScriptedServer server(std::string("HTTP/1.1 200 OK\r\nX-Pad: ") + std::string(9000, 'a'), true);
    EXPECT_EQ(failure_of(server), ErrorCode::HTTP_HEADER_TOO_LARGE);
}

TEST(HttpClientResponseTest, ReportsPartialResponses) {
    {
        // The peer closes in the middle of the status line.
        ScriptedServer server("HTTP/1.1 200 OK\r\n");
        EXPECT_EQ(failure_of(server), ErrorCode::HTTP_PARTIAL_RESPONSE);
    }
    {
        // The body is shorter than the advertised Content-Length.
        ScriptedServer server("HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nabc");
        EXPECT_EQ(failure_of(server), ErrorCode::HTTP_PARTIAL_RESPONSE);
    }
}

TEST(HttpClientResponseTest, RefusesUpgradesAndUnknownCodings) {
    {
        ScriptedServer server("HTTP/1.1 101 Switching Protocols\r\n\r\n");
        EXPECT_EQ(failure_of(server), ErrorCode::HTTP_PROTOCOL_UNSUPPORTED);
    }
    {
        // gzip in front of chunked is a compression layer this client does not undo;
        // saying so beats returning bytes the caller would read as plain text.
        ScriptedServer server(
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, chunked\r\n\r\n0\r\n\r\n");
        EXPECT_EQ(failure_of(server), ErrorCode::HTTP_PROTOCOL_UNSUPPORTED);
    }
}

TEST(HttpClientResponseTest, ReadsAResponseWithNoFrameUntilThePeerCloses) {
    // RFC 9112: no length and no chunking means the body ends where the peer closes. The
    // socket is gone by then, so the answer is the last one this connection can carry.
    ScriptedServer server("HTTP/1.1 200 OK\r\nX-Done: 1\r\n\r\ntrailing");
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 500, 500});
    const auto response = client.get("/");
    EXPECT_FALSE(server.request().empty()) << "the request has to have been sent";
    server.join();

    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->status, 200);
    EXPECT_EQ(response->body, "trailing");
}

TEST(HttpClientResponseTest, AcceptsAHeadResponseWithoutLength) {
    ScriptedServer server("HTTP/1.1 200 OK\r\n\r\n");
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 500, 500});
    const auto response = client.head("/");
    server.join();

    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->status, 200);
    EXPECT_TRUE(response->body.empty());
}

TEST(HttpClientRequestTest, WritesTheCallerHostOnce) {
    ScriptedServer server("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 500, 500});
    client.set_header("host", "other:8080");
    const auto response = client.get("/");
    server.join();

    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    const std::string& sent = server.request();
    EXPECT_EQ(sent.find("Host: "), std::string::npos);
    EXPECT_NE(sent.find("host: other:8080\r\n"), std::string::npos);
}

TEST(HttpClientRequestTest, UsesTheAbsoluteFormAuthority) {
    ScriptedServer server("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 500, 500});
    const auto response = client.get("http://example.com:81/x");
    server.join();

    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    const std::string& sent = server.request();
    EXPECT_NE(sent.find("GET http://example.com:81/x HTTP/1.1\r\n"), std::string::npos);
    EXPECT_NE(sent.find("Host: example.com:81\r\n"), std::string::npos);
}

TEST(HttpClientRequestTest, AgreesWithACallerLengthAndWritesItOnce) {
    ScriptedServer server("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 500, 500});
    client.set_header("Content-Length", "7");
    const auto response = client.post("/", "payload", "text/plain");
    server.join();

    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    const std::string& sent = server.request();
    EXPECT_EQ(sent.find("Content-Length: 7"), sent.rfind("Content-Length: 7"));
}

TEST(HttpClientRequestTest, RefusesALengthThatContradictsTheBody) {
    HttpClient client("127.0.0.1", 9, HttpClientOptions{200, 500, 500});
    client.set_header("Content-Length", "9");
    const auto response = client.post("/", "payload");
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST(HttpClientRequestTest, RefusesACallerTransferCoding) {
    HttpClient client("127.0.0.1", 9, HttpClientOptions{200, 500, 500});
    client.set_header("Transfer-Encoding", "chunked");
    const auto response = client.post("/", "payload");
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST(HttpClientRequestTest, RefusesAHeaderThatWouldInjectALine) {
    HttpClient client("127.0.0.1", 9, HttpClientOptions{200, 500, 500});
    client.set_header("X-Pad", "a\r\nX-Smuggled: b");
    const auto response = client.get("/");
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::INVALID_ARGUMENT);
}

// A redirect destination this client cannot follow is refused with a code that says why;
// one it can resolve against its own endpoint is followed like any other.
TEST(HttpClientRedirectTest, RefusesALocationThatIsNotATarget) {
    ScriptedServer server("HTTP/1.1 302 Found\r\nLocation: http:/x\r\nContent-Length: 0\r\n\r\n");
    EXPECT_EQ(failure_of(server), ErrorCode::HTTP_MALFORMED_RESPONSE);
}

TEST(HttpClientRedirectTest, RefusesAnAuthorityFormLocation) {
    // authority-form names a host:port and no path. This client is bound to one endpoint,
    // so there is nothing for it to resolve that against.
    ScriptedServer server(
        "HTTP/1.1 302 Found\r\nLocation: example.com:80\r\nContent-Length: 0\r\n\r\n");
    EXPECT_EQ(failure_of(server), ErrorCode::HTTP_REDIRECT_CROSS_ORIGIN);
}

TEST(HttpClientRedirectTest, RefusesALocationOnAnotherScheme) {
    // A https destination is another transport, not another path on this one.
    ScriptedServer server(
        "HTTP/1.1 302 Found\r\nLocation: https://127.0.0.1:1/x\r\nContent-Length: 0\r\n\r\n");
    EXPECT_EQ(failure_of(server), ErrorCode::HTTP_REDIRECT_CROSS_ORIGIN);
}

TEST(HttpClientRedirectTest, RejectsAnAbsoluteLocationWithAMalformedPort) {
    for (const std::string& port : {std::string(), std::string("8o80"), std::string("99999")}) {
        ScriptedServer server("HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:" + port +
                              "/x\r\nContent-Length: 0\r\n\r\n");
        EXPECT_EQ(failure_of(server), ErrorCode::HTTP_MALFORMED_RESPONSE) << "port=" << port;
    }
}

TEST(HttpClientRedirectTest, FollowsAnAbsoluteLocationThatNamesNoPath) {
    ScriptedServer server(std::vector<std::string>{});
    const std::uint16_t port = server.port();
    server.set_replies(std::vector<std::string>{
        "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:" + std::to_string(port) +
            "\r\nContent-Length: 0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok"});
    server.start();
    HttpClient client("127.0.0.1", port, HttpClientOptions{200, 500, 500});
    const auto response = client.get("/start");
    server.join();

    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->body, "ok");
    // An absolute destination with no path means the root.
    EXPECT_NE(server.request().find("GET / HTTP/1.1\r\n"), std::string::npos);
}

TEST(HttpClientRedirectTest, HandsBackARedirectThatNamesNoDestination) {
    ScriptedServer server("HTTP/1.1 302 Found\r\nContent-Length: 0\r\n\r\n");
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 500, 500});
    const auto response = client.get("/start");
    server.join();

    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->status, 302);
}

TEST(HttpClientRedirectTest, KeepsAnExtensionMethodOnARedirect) {
    // 301 and 302 rewrite POST to GET; an extension method keeps its shape, body
    // included, because guessing what it means as a GET would change the request.
    ScriptedServer server(std::vector<std::string>{
        "HTTP/1.1 302 Found\r\nLocation: /next\r\nContent-Length: 0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok"});
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 500, 500});
    const auto response = client.request(HttpMethod{"PROPFIND"}, "/start", "payload", "text/plain");
    server.join();

    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    const std::string& sent = server.request();
    EXPECT_NE(sent.find("PROPFIND /next HTTP/1.1\r\n"), std::string::npos);
    EXPECT_NE(sent.find("payload"), sent.rfind("payload"));
}

TEST(HttpClientRequestTest, RefusesAnEmptyMethodToken) {
    HttpClient client("127.0.0.1", 9, HttpClientOptions{200, 500, 500});
    const auto response = client.request(HttpMethod{}, "/");
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST(HttpClientRequestTest, RefusesACallerLengthThatIsNotACount) {
    // The caller's Content-Length is held to the bytes this call carries; one that is
    // empty or not a number can never agree with them.
    for (const std::string& value : {std::string(), std::string("7x")}) {
        HttpClient client("127.0.0.1", 9, HttpClientOptions{200, 500, 500});
        client.set_header("Content-Length", value);
        const auto response = client.post("/", "payload");
        ASSERT_FALSE(response.has_value()) << "value=" << value;
        EXPECT_EQ(response.error(), ErrorCode::INVALID_ARGUMENT);
    }
}

TEST(HttpClientResponseTest, SkipsAnInterimResponseToTheFinalOne) {
    // 100 announces that the final answer is still coming: it is read and dropped, because a
    // caller handed an interim document would act on a response the peer never sent.
    ScriptedServer server(
        "HTTP/1.1 100 Continue\r\n\r\n"
        "HTTP/1.1 201 Created\r\nContent-Length: 2\r\n\r\nok");
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 500, 500});
    const auto response = client.get("/");
    server.join();

    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->status, 201);
    EXPECT_EQ(response->body, "ok");
}

TEST(HttpClientResponseTest, StopsSkippingInterimAnswersThatNeverEnd) {
    // A peer that keeps saying "not yet" has not answered; the bound is what ends the wait.
    std::string reply;
    for (std::size_t i = 0; i < tinyrpc::HTTP_MAX_INTERIM_RESPONSES + 2; ++i) {
        reply += "HTTP/1.1 100 Continue\r\n\r\n";
    }
    ScriptedServer server(reply);
    EXPECT_EQ(failure_of(server), ErrorCode::HTTP_MALFORMED_RESPONSE);
}

TEST(HttpClientResponseTest, BoundsAChunkSizeLineByTheHeaderLimit) {
    // A chunk-size line that never terminates is bounded by the header limit instead of
    // being read until the peer runs out.
    std::string reply = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
    reply += std::string(200, 'a');
    ScriptedServer server(reply);
    server.start();

    HttpClientOptions options;
    options.limits.max_header_size = 64;
    HttpClient client("127.0.0.1", server.port(), options);
    const auto response = client.get("/");
    server.join();
    EXPECT_EQ(response.error(), ErrorCode::HTTP_MALFORMED_RESPONSE);
}

TEST(HttpClientResponseTest, ReportsAChunkedBodyCutShortByThePeer) {
    ScriptedServer server("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n");
    EXPECT_EQ(failure_of(server), ErrorCode::HTTP_PARTIAL_RESPONSE);
}

TEST(HttpClientResponseTest, ReportsATrailerCutShortByThePeer) {
    ScriptedServer server("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n");
    EXPECT_EQ(failure_of(server), ErrorCode::HTTP_PARTIAL_RESPONSE);
}

TEST(HttpClientResponseTest, ReadsAChunkExtensionAndUppercaseHexSizes) {
    ScriptedServer server(
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3;name=value\r\nabc\r\nA\r\n"
        "0123456789\r\n0\r\n\r\n");
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 500, 500});
    const auto response = client.get("/");
    server.join();

    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->body, "abc0123456789");
}

TEST(HttpClientResponseTest, RejectsAChunkSizeLineThatIsEmptyOrTooLong) {
    for (const std::string& line : {std::string(), std::string("00000000000000001")}) {
        ScriptedServer server("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n" + line +
                              "\r\n");
        EXPECT_EQ(failure_of(server), ErrorCode::HTTP_MALFORMED_RESPONSE);
    }
}

TEST(HttpClientResponseTest, RejectsAChunkSizedAboveTheResponseLimit) {
    // 0xFFFFFF is 16 MiB, past the 256 KiB a response may carry: refused from the size
    // line alone, before a byte of the chunk is buffered.
    ScriptedServer server("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nFFFFFF\r\n");
    EXPECT_EQ(failure_of(server), ErrorCode::HTTP_BODY_TOO_LARGE);
}

TEST(HttpClientResponseTest, RejectsAChunkWithoutItsTerminatingCrlf) {
    ScriptedServer server("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabcXX");
    EXPECT_EQ(failure_of(server), ErrorCode::HTTP_MALFORMED_RESPONSE);
}

TEST(HttpClientResponseTest, KeepsAOnePointZeroSocketOnlyWhenAskedTo) {
    ScriptedServer server(std::vector<std::string>{
        "HTTP/1.0 200 OK\r\nConnection: keep-alive\r\nContent-Length: 2\r\n\r\nok",
        "HTTP/1.0 200 OK\r\nConnection: keep-alive\r\nContent-Length: 3\r\n\r\nok2"});
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 500, 500});
    const auto first = client.get("/a");
    const auto second = client.get("/b");
    server.join();

    ASSERT_TRUE(first.has_value()) << tinyrpc::to_string(first.error());
    ASSERT_TRUE(second.has_value()) << tinyrpc::to_string(second.error());
    EXPECT_EQ(second->body, "ok2");
    // HTTP/1.0 closes by default, so only the peer's own header makes the second request
    // share the first socket.
    EXPECT_EQ(client.reused_request_count(), 1U);
}

TEST(HttpClientResponseTest, StopsReusingWhenCloseFollowsKeepAlive) {
    ScriptedServer server(std::vector<std::string>{
        "HTTP/1.1 200 OK\r\nConnection: keep-alive, close\r\nContent-Length: 2\r\n\r\nok",
        "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nok2"});
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 500, 500});
    const auto first = client.get("/a");
    const auto second = client.get("/b");
    server.join();

    ASSERT_TRUE(first.has_value()) << tinyrpc::to_string(first.error());
    // `close` among the tokens wins over `keep-alive`, so the socket carries no second
    // request and there is no second answer to read.
    EXPECT_FALSE(second.has_value());
    EXPECT_EQ(client.reused_request_count(), 0U);
}

TEST(HttpClientResponseTest, ReadsLowercaseHexChunkSizes) {
    ScriptedServer server(
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nc\r\n0123456789ab\r\n0\r\n\r\n");
    server.start();
    HttpClient client("127.0.0.1", server.port(), HttpClientOptions{200, 500, 500});
    const auto response = client.get("/");
    server.join();

    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->body, "0123456789ab");
}

TEST(HttpClientResponseTest, ReadsAChunkThatArrivesInPieces) {
    // The size line lands on its own, so the data read has to pull bytes rather than
    // assume the chunk arrived with the head.
    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    RawPeer peer(std::move(listener), [](tinyrpc::NativeSocket fd) {
        char sink[4096];
        // Only the shape of the answer matters here.
        (void)tinyrpc::test::recv_bytes(fd, sink, sizeof(sink), 0);
        write_raw(fd, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        write_raw(fd, "hello\r\n0\r\n\r\n");
    });

    HttpClient client("127.0.0.1", port, HttpClientOptions{200, 500, 500});
    const auto response = client.get("/");
    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->body, "hello");
}

TEST(HttpClientResponseTest, RejectsAChunkedBodyThatAddsUpPastTheLimit) {
    // Each size line fits the 256 KiB a response may carry; together they are one byte
    // too many, and the second size line alone is enough to say so. Both are deliberately
    // tiny: the whole answer lands in one segment, so no verdict depends on how the peer
    // stops talking. The socket is held open for the same reason -- a close that resets
    // the connection would otherwise drop a tail still in flight and the client would
    // report a partial response instead of the limit it was asked about.
    std::string reply = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
    reply += "1\r\na\r\n";
    reply += "40000\r\n";
    ScriptedServer server(reply, true);
    EXPECT_EQ(failure_of(server), ErrorCode::HTTP_BODY_TOO_LARGE);
}

TEST(HttpClientResponseTest, TriesEveryAddressANameResolvesTo) {
    // A name can answer with more than one address. An unreachable one must not hide the
    // ones behind it, so every address is dialled before the failure is reported.
    std::uint16_t port = 0;
    {
        auto listener = tinyrpc::create_tcp_listener("127.0.0.1", 0);
        ASSERT_TRUE(listener.has_value());
        const auto bound = tinyrpc::bound_port(listener->get());
        ASSERT_TRUE(bound.has_value());
        port = bound.value();
    }
    HttpClient client("localhost", port, HttpClientOptions{200, 500, 500});
    EXPECT_FALSE(client.get("/").has_value());
}

// Sends raw bytes to a listener and returns everything the peer wrote back.
std::string raw_exchange(std::uint16_t port, std::string_view request) {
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

class HttpServerProtocolTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        (void)server_.route(HttpMethod::GET, "/ok", [](const tinyrpc::http::HttpRequest&) {
            HttpResponse response;
            response.status = codes::OK;
            response.body = "ok";
            return response;
        });
        (void)server_.route(HttpMethod::POST, "/ok", [](const tinyrpc::http::HttpRequest&) {
            HttpResponse response;
            response.status = codes::OK;
            response.body = "post";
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

    std::string exchange(std::string_view request) const {
        return raw_exchange(server_.port(), request);
    }

    DefaultReactor reactor_;
    HttpServer server_{reactor_};
    std::thread loop_;
};

TEST_F(HttpServerProtocolTest, AnswersRequestsWithTheRoutedBody) {
    const std::string response = exchange("GET /ok HTTP/1.0\r\n\r\n");
    EXPECT_NE(response.find("HTTP/1.0 200 OK"), std::string::npos);
    EXPECT_NE(response.find("\r\n\r\nok"), std::string::npos);
}

TEST_F(HttpServerProtocolTest, RoutesOnTheMethodTokenNotOnThePostFallback) {
    // Before the token model every non-GET method shared the "POST " route key, so a
    // PUT reached the POST handler by accident. It now has a key of its own, misses, and
    // is answered with 405 plus the methods this path does serve.
    const std::string put_response = exchange("PUT /ok HTTP/1.0\r\n\r\n");
    EXPECT_NE(put_response.find("405"), std::string::npos);
    EXPECT_NE(put_response.find("Allow: GET, HEAD, POST, OPTIONS"), std::string::npos);
    EXPECT_EQ(put_response.find("\r\n\r\npost"), std::string::npos);

    const std::string post_response = exchange("POST /ok HTTP/1.0\r\n\r\n");
    EXPECT_NE(post_response.find("\r\n\r\npost"), std::string::npos);
}

TEST_F(HttpServerProtocolTest, RejectsOversizedBodiesWith413) {
    const std::string response = exchange("POST /ok HTTP/1.0\r\nContent-Length: 999999999\r\n\r\n");
    EXPECT_NE(response.find("413"), std::string::npos);
}

TEST_F(HttpServerProtocolTest, RejectsOversizedHeadersWith431) {
    std::string request = "GET /ok HTTP/1.0\r\nX-Pad: ";
    request += std::string(9000, 'a');
    const std::string response = exchange(request);
    EXPECT_NE(response.find("431"), std::string::npos);
}

TEST_F(HttpServerProtocolTest, RejectsMalformedRequestsWith400) {
    const std::string response = exchange("GET /ok HTTP/1.0\r\nNoColon\r\n\r\n");
    EXPECT_NE(response.find("400"), std::string::npos);
}

TEST_F(HttpServerProtocolTest, ServesUnknownPathsWith404) {
    const std::string response = exchange("GET /nope HTTP/1.0\r\n\r\n");
    EXPECT_NE(response.find("404"), std::string::npos);
}

}  // namespace http_protocol_edge_test
