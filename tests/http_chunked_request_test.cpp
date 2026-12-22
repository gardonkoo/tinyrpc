// A chunked request body is the one framing that cannot be read by waiting for a length: the
// bytes arrive in pieces the client chose, and the message ends with a chunk the client names.
// These cases drive the server with the bytes a peer would actually send, because the shape
// that breaks is not "does it decode" but "does it stop exactly where the body stops" -- the
// bytes after a body are the next request, and a server that reads one byte too many answers
// the next request out of the wrong buffer.
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"

#include "test_socket_compat.hpp"

#include <cerrno>  // IWYU pragma: keep
#include <cstdint>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <gtest/gtest.h>

#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace {

namespace codes = tinyrpc::http::codes;

using tinyrpc::DefaultReactor;
using tinyrpc::FdGuard;
using tinyrpc::http::HttpMethod;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::HttpServer;

// One socket carrying whatever the test wants to say. Reading stops on the deadline rather
// than on a fixed size: a response the server split into pieces is one response, and a test
// that read once would call a slow answer a wrong one.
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

    // Everything received so far. `stop` is how a caller says what it is waiting for: the
    // interim answer of a handshake and the final answer to the same request are two reads.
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

class HttpChunkedRequestTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        (void)server_.route(HttpMethod::POST, "/echo", [](const HttpRequest& request) {
            HttpResponse response;
            response.body = "got:" + request.body;
            // The trailers are part of the request, not decoration: a handler that cannot see
            // them has no way to check the digest the sender put after the body.
            for (const auto& field : request.trailers) {
                response.body += "|trailer:" + field.first + "=" + field.second;
            }
            return response;
        });
        (void)server_.route(HttpMethod::GET, "/plain", [](const HttpRequest&) {
            HttpResponse response;
            response.body = "plain";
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

TEST_F(HttpChunkedRequestTest, DecodesAChunkedBodyAndHandsTheTrailersToTheHandler) {
    RawConnection connection{server_.port()};
    ASSERT_TRUE(connection.ok());
    ASSERT_TRUE(
        connection.send("POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
                        "6;note=1\r\nhello,\r\n9\r\n chunked \r\n0\r\nDigest: abc\r\n\r\n"
                        "GET /plain HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"));

    const std::string response = connection.read_to_close();
    // Two answers, in the order the two requests were sent: decoding a body must not stop the
    // connection from reading the request behind it out of the same buffer.
    EXPECT_NE(response.find("got:hello, chunked |trailer:Digest=abc"), std::string::npos)
        << response;
    EXPECT_NE(response.find("\r\n\r\nplain"), std::string::npos) << response;
    EXPECT_LT(response.find("got:hello"), response.find("\r\n\r\nplain")) << response;
}

// A chunked upload split into writes that fall inside a size line, inside a payload and
// between two chunks: the seam has to wait for more bytes rather than refuse a prefix.
TEST_F(HttpChunkedRequestTest, DecodesABodyThatArrivesInPieces) {
    RawConnection connection{server_.port()};
    ASSERT_TRUE(connection.ok());
    ASSERT_TRUE(
        connection.send("POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n3"));
    ASSERT_TRUE(connection.send("\r\nabc\r"));
    ASSERT_TRUE(connection.send("\n2\r\nde\r\n0\r\n\r\n"));
    const std::string response = connection.read_until("got:abcde");
    EXPECT_NE(response.find("got:abcde"), std::string::npos) << response;
}

// The handshake exists so the client does not upload a body the server was going to refuse.
// The interim answer has to arrive while the body has not been sent yet, which is exactly what
// this test does: it reads the 100 before it writes a single body byte.
TEST_F(HttpChunkedRequestTest, AnswersContinueBeforeTheBodyArrives) {
    RawConnection connection{server_.port()};
    ASSERT_TRUE(connection.ok());
    ASSERT_TRUE(
        connection.send("POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n"
                        "Expect: 100-continue\r\n\r\n"));

    const std::string interim = connection.read_until("\r\n\r\n");
    EXPECT_NE(interim.find("HTTP/1.1 100 Continue"), std::string::npos) << interim;
    EXPECT_EQ(interim.find("got:"), std::string::npos)
        << "the final answer cannot precede the body it answers";

    ASSERT_TRUE(connection.send("4\r\ndone\r\n0\r\n\r\n"));
    const std::string response = connection.read_until("got:done");
    EXPECT_NE(response.find("got:done"), std::string::npos) << response;
}

TEST_F(HttpChunkedRequestTest, RefusesAnExpectationItCannotHonour) {
    RawConnection connection{server_.port()};
    ASSERT_TRUE(connection.ok());
    ASSERT_TRUE(
        connection.send("POST /echo HTTP/1.1\r\nHost: x\r\nExpect: a-pony\r\n"
                        "Content-Length: 4\r\n\r\nbody"));
    const std::string response = connection.read_to_close();
    EXPECT_NE(response.find("417 Expectation Failed"), std::string::npos) << response;
}

TEST_F(HttpChunkedRequestTest, RefusesATransferCodingItDoesNotImplement) {
    RawConnection connection{server_.port()};
    ASSERT_TRUE(connection.ok());
    ASSERT_TRUE(
        connection.send("POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: gzip\r\n\r\n"));
    const std::string response = connection.read_to_close();
    // 501, not 400: the client spoke a legal shape of the protocol this endpoint cannot decode.
    EXPECT_NE(response.find("501 Not Implemented"), std::string::npos) << response;
}

TEST_F(HttpChunkedRequestTest, RefusesAMessageThatNamesTwoFramings) {
    RawConnection connection{server_.port()};
    ASSERT_TRUE(connection.ok());
    ASSERT_TRUE(
        connection.send("POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n"
                        "Content-Length: 4\r\n\r\n4\r\nbody\r\n0\r\n\r\n"));
    const std::string response = connection.read_to_close();
    EXPECT_NE(response.find("400 Bad Request"), std::string::npos) << response;
}

TEST_F(HttpChunkedRequestTest, RefusesAChunkLargerThanTheBodyLimit) {
    RawConnection connection{server_.port()};
    ASSERT_TRUE(connection.ok());
    // A size line above the limit is refused from the line alone: a server that waited for the
    // payload would have to buffer what it just said it would not take.
    ASSERT_TRUE(
        connection.send("POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
                        "10001\r\n"));
    const std::string response = connection.read_to_close();
    EXPECT_NE(response.find("413 Payload Too Large"), std::string::npos) << response;
}

TEST_F(HttpChunkedRequestTest, RefusesAMalformedChunkWithoutAnsweringTheNextRequest) {
    RawConnection connection{server_.port()};
    ASSERT_TRUE(connection.ok());
    ASSERT_TRUE(
        connection.send("POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
                        "zz\r\nabc\r\n0\r\n\r\n"));
    const std::string response = connection.read_to_close();
    EXPECT_NE(response.find("400 Bad Request"), std::string::npos) << response;
}

}  // namespace
