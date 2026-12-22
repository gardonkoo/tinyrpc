// An upgrade is the one request whose answer is not the end of the conversation: after the
// switch the bytes on the socket are no longer HTTP, and whoever speaks them next has to start
// exactly where HTTP stopped. These cases hold onto the two properties that break silently --
// the peer is told it switched before the new protocol writes, and the bytes already read are
// handed over rather than lost.
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"
#include "tinyrpc/http/protocol_mux.hpp"

#include "test_socket_compat.hpp"

#include <cerrno>  // IWYU pragma: keep
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <gtest/gtest.h>

#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace {

using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::FdGuard;
using tinyrpc::http::HttpMethod;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::HttpServer;
using tinyrpc::http::ProtocolMux;

// One socket carrying whatever the test wants to say.
class RawConnection {
public:
    explicit RawConnection(std::uint16_t port)
        : socket_(tinyrpc::connect_tcp("127.0.0.1", port, 2000)) {}

    bool ok() const { return socket_.has_value(); }

    bool send(std::string_view bytes) {
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const std::ptrdiff_t sent =
                tinyrpc::test::send_bytes(socket_->get(), bytes.data() + offset,
                                          bytes.size() - offset, tinyrpc::SEND_NO_SIGNAL_FLAGS);
            if (sent <= 0) {
                return false;
            }
            offset += static_cast<std::size_t>(sent);
        }
        return true;
    }

    std::string read_until(std::string_view marker) {
        while (received_.find(marker) == std::string::npos) {
            if (!pump()) {
                break;
            }
        }
        return received_;
    }

    std::string read_to_close() {
        while (pump()) {
        }
        return received_;
    }

    // Reads until `count` bytes follow `marker`. What arrives in one read on an idle machine
    // can arrive in two on a busy one, so a test that only looked at the first read would be
    // asserting the scheduler's behaviour rather than the server's.
    std::string read_after(std::string_view marker, std::size_t count) {
        while (true) {
            const std::size_t at = received_.find(marker);
            if (at != std::string::npos && received_.size() >= at + marker.size() + count) {
                break;
            }
            if (!pump()) {
                break;
            }
        }
        return received_;
    }

private:
    bool pump() {
        char chunk[4096];
        const std::ptrdiff_t received =
            tinyrpc::test::recv_bytes(socket_->get(), chunk, sizeof(chunk), 0);
        if (received > 0) {
            received_.append(chunk, static_cast<std::size_t>(received));
            return true;
        }
        if (received == 0) {
            return false;
        }
        if (errno == EINTR) {
            return true;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            pollfd pending{};
            pending.fd = socket_->get();
            pending.events = POLLIN;
            if (tinyrpc::test::poll(&pending, 1, 2000) <= 0) {
                return false;
            }
            return true;
        }
        return false;
    }

    tinyrpc::Expected<FdGuard> socket_;
    std::string received_;
};

class HttpUpgradeTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        (void)server_.route(HttpMethod::GET, "/health", [](const HttpRequest&) {
            HttpResponse response;
            response.body = "ok";
            return response;
        });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_.stop();
    }

    void run() {
        ASSERT_TRUE(server_.start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    DefaultReactor reactor_;
    HttpServer server_{reactor_};
    std::thread loop_;
};

// The switch answer, then the connection: the handler writes through the transport it was
// given, which is only possible if the handover really moved the socket instead of closing it.
TEST_F(HttpUpgradeTest, HandsTheTransportAndTheBytesAfterTheHeadToTheHandler) {
    std::string buffered;
    bool called = false;
    server_.set_upgrade_handler([&](HttpServer::Upgrade upgrade) {
        called = true;
        buffered = upgrade.buffered;
        const std::string marker = "took:" + upgrade.buffered;
        (void)upgrade.transport->write(BufferView{marker.data(), marker.size()});
        return true;
    });
    run();

    RawConnection connection{server_.port()};
    ASSERT_TRUE(connection.ok());
    // The peer does not wait for the answer before it starts speaking the new protocol, which
    // is why the bytes that arrived with the request have to travel with the handover.
    ASSERT_TRUE(
        connection.send("GET /chat HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\n"
                        "Connection: Upgrade\r\n\r\nEARLY-FRAME"));

    const std::string response = connection.read_to_close();
    EXPECT_TRUE(called);
    EXPECT_EQ(buffered, "EARLY-FRAME") << "the bytes after the head belong to the new protocol";
    EXPECT_NE(response.find("HTTP/1.1 101 Switching Protocols\r\n"), std::string::npos) << response;
    EXPECT_NE(response.find("Upgrade: websocket\r\n"), std::string::npos) << response;
    EXPECT_NE(response.find("Connection: Upgrade\r\n"), std::string::npos) << response;
    EXPECT_EQ(response.find("Connection: close"), std::string::npos)
        << "a switch answer that also says close tells the peer both things at once";
    EXPECT_NE(response.find("took:EARLY-FRAME"), std::string::npos)
        << "the handler never got a working socket: " << response;
}

// A tunnel is the other shape of the same handover: the answer is a bare status, because
// everything after it is the peer's traffic and the peer's traffic is not a document.
TEST_F(HttpUpgradeTest, AnswersAConnectTunnelWithABareStatus) {
    bool called = false;
    server_.set_upgrade_handler([&](HttpServer::Upgrade upgrade) {
        called = true;
        const std::string marker = "tunnel-open";
        (void)upgrade.transport->write(BufferView{marker.data(), marker.size()});
        return true;
    });
    run();

    RawConnection connection{server_.port()};
    ASSERT_TRUE(connection.ok());
    ASSERT_TRUE(
        connection.send("CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n"));

    const std::string response = connection.read_to_close();
    EXPECT_TRUE(called);
    EXPECT_NE(response.find("HTTP/1.1 200 OK\r\n\r\n"), std::string::npos) << response;
    EXPECT_EQ(response.find("Content-Length"), std::string::npos)
        << "a tunnel answer that named a length would look like a document: " << response;
    EXPECT_EQ(response.find("Upgrade:"), std::string::npos) << response;
    EXPECT_NE(response.find("tunnel-open"), std::string::npos) << response;
}

// Nowhere to put the connection is a refusal, not a half-switch: the peer is still speaking
// HTTP/1, and it must be told so before it starts speaking something else.
TEST_F(HttpUpgradeTest, RefusesAnUpgradeItHasNowhereToPut) {
    run();

    RawConnection connection{server_.port()};
    ASSERT_TRUE(connection.ok());
    ASSERT_TRUE(
        connection.send("GET /chat HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\n"
                        "Connection: Upgrade\r\n\r\n"));

    const std::string response = connection.read_to_close();
    EXPECT_NE(response.find("501 Not Implemented"), std::string::npos) << response;
    EXPECT_EQ(response.find("101"), std::string::npos) << response;
}

// The reason the mux installs the handover itself: `Upgrade: h2c` on the HTTP/1 arm is an
// HTTP/2 connection from the next byte on, so the arm that decided HTTP/1 has to be able to
// hand it to the arm that speaks HTTP/2, with the bytes it had already read.
TEST_F(HttpUpgradeTest, HandsAnH2cUpgradeToTheHttp2ArmOfTheMux) {
    tinyrpc::http::HttpServer http1{reactor_};
    (void)http1.route(HttpMethod::GET, "/health", [](const HttpRequest&) {
        HttpResponse response;
        response.body = "http1";
        return response;
    });
    tinyrpc::http2::Http2Server http2{reactor_};
    http2.route("/echo/Echo", [](const tinyrpc::http2::GrpcRequest& request) {
        tinyrpc::http2::GrpcReply reply;
        reply.message = request.message;
        return reply;
    });
    ProtocolMux mux{reactor_};
    mux.use_http1(http1);
    mux.use_http2(http2);
    ASSERT_TRUE(mux.start("127.0.0.1", 0).has_value());
    loop_ = std::thread([this] { (void)reactor_.run(); });

    RawConnection dialed{mux.port()};
    ASSERT_TRUE(dialed.ok());
    ASSERT_TRUE(
        dialed.send("GET /health HTTP/1.1\r\nHost: x\r\nUpgrade: h2c\r\n"
                    "Connection: Upgrade, HTTP2-Settings\r\n\r\n"));

    const std::string response = dialed.read_after("\r\n\r\n", 9);
    EXPECT_NE(response.find("HTTP/1.1 101 Switching Protocols\r\n"), std::string::npos) << response;
    // The HTTP/2 arm opens by sending its SETTINGS frame: a 9-byte header whose type is 0x04,
    // and the frame header is the first thing after the blank line that ended HTTP/1.
    const std::size_t after = response.find("\r\n\r\n");
    ASSERT_NE(after, std::string::npos) << response;
    const std::string trailing = response.substr(after + 4);
    ASSERT_GE(trailing.size(), 9U) << "the HTTP/2 arm never took the connection over: " << response;
    EXPECT_EQ(static_cast<unsigned char>(trailing[3]), 0x04)
        << "expected an HTTP/2 SETTINGS frame from the new owner";

    // The loop has to be stopped before anything unregisters its descriptors: `stop()` on the
    // mux and on both servers touches the reactor's bookkeeping, and reaching into it from
    // this thread while the reactor is still running is a data race, not a teardown.
    reactor_.stop();
    if (loop_.joinable()) {
        loop_.join();
    }
    mux.stop();
    http1.stop();
    http2.stop();
}

}  // namespace
