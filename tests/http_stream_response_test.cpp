// A streamed answer is the shape of a question whose answer is not ready when the request
// arrives: an event feed, a large download, a trace that keeps talking. The two properties
// these cases hold onto are the ones a whole-response API cannot give -- the head reaches the
// peer before the body exists, and the peer can tell where the body ends because the framing
// says so. Both are read off the wire rather than inferred, since the failure mode is a client
// waiting forever for bytes it was never told were finished.
#include "tinyrpc/http/body.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"
#include "tinyrpc/http/http_stream.hpp"

#include "test_socket_compat.hpp"

#include <atomic>
#include <cerrno>  // IWYU pragma: keep
// steady_clock and its durations are named directly below; another header happens to
// declare them today, and what this case waits on must not depend on that staying true.
#include <chrono>  // IWYU pragma: keep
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
using tinyrpc::Expected;
using tinyrpc::FdGuard;
using tinyrpc::http::HttpMethod;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpServer;
using tinyrpc::http::HttpStream;
using tinyrpc::http::HttpTrailerList;

// One socket carrying whatever the test wants to say, reading until a marker shows up rather
// than until a size is reached: a streamed answer is deliberately split, and a test that read
// once would call a slow piece a missing one.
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

class HttpStreamResponseTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        ASSERT_TRUE(server_
                        .route(HttpMethod::GET, "/plain",
                               [](const HttpRequest&) {
                                   tinyrpc::http::HttpResponse response;
                                   response.body = "plain";
                                   return response;
                               })
                        .has_value());
        ASSERT_TRUE(server_
                        .route_stream(HttpMethod::GET, "/events",
                                      [](const HttpRequest&, HttpStream& stream) {
                                          Expected<void> written =
                                              stream.start(codes::OK, "text/event-stream");
                                          if (!written) {
                                              return written;
                                          }
                                          written = stream.write("event: one\n\n");
                                          if (!written) {
                                              return written;
                                          }
                                          HttpTrailerList trailers;
                                          trailers.emplace_back("Digest", "abc");
                                          return stream.finish(trailers);
                                      })
                        .has_value());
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

TEST_F(HttpStreamResponseTest, FramesTheBodyAndCarriesTheTrailers) {
    RawConnection connection{server_.port()};
    ASSERT_TRUE(connection.ok());
    ASSERT_TRUE(connection.send("GET /events HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"));

    const std::string response = connection.read_to_close();
    EXPECT_NE(response.find("HTTP/1.1 200 OK\r\n"), std::string::npos) << response;
    // No length, because nobody has counted the body: the chunks are the framing, and a peer
    // that reads until close would hang on a keep-alive connection without them.
    EXPECT_NE(response.find("Transfer-Encoding: chunked\r\n"), std::string::npos) << response;
    EXPECT_EQ(response.find("Content-Length"), std::string::npos) << response;
    EXPECT_NE(response.find("Content-Type: text/event-stream\r\n"), std::string::npos) << response;
    EXPECT_NE(response.find("\r\n\r\nc\r\nevent: one\n\n\r\n"), std::string::npos) << response;
    // The last chunk and the trailers after it: a receiver that stops at the payload loses the
    // digest the sender put out of band.
    EXPECT_NE(response.find("0\r\nDigest: abc\r\n\r\n"), std::string::npos) << response;
    EXPECT_LT(response.find("event: one"), response.find("0\r\nDigest: abc")) << response;
}

// The head and the first piece must reach the peer while the handler still holds the rest.
// The gate makes that ordering observable: the handler cannot produce its second event until
// the test has read the first one, so a server that buffered the answer would deadlock here
// instead of passing.
TEST_F(HttpStreamResponseTest, DeliversTheHeadAndTheFirstPieceBeforeTheAnswerIsWhole) {
    std::atomic<bool> first_seen{false};
    ASSERT_TRUE(server_
                    .route_stream(HttpMethod::GET, "/gated",
                                  [&first_seen](const HttpRequest&, HttpStream& stream) {
                                      Expected<void> written =
                                          stream.start(codes::OK, "text/event-stream");
                                      if (!written) {
                                          return written;
                                      }
                                      written = stream.write("event: first\n\n");
                                      if (!written) {
                                          return written;
                                      }
                                      const auto deadline = std::chrono::steady_clock::now() +
                                                            std::chrono::seconds(5);
                                      while (!first_seen.load(std::memory_order_acquire) &&
                                             std::chrono::steady_clock::now() < deadline) {
                                          std::this_thread::sleep_for(std::chrono::milliseconds(2));
                                      }
                                      written = stream.write("event: second\n\n");
                                      if (!written) {
                                          return written;
                                      }
                                      return stream.finish();
                                  })
                    .has_value());

    RawConnection connection{server_.port()};
    ASSERT_TRUE(connection.ok());
    ASSERT_TRUE(connection.send("GET /gated HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"));

    const std::string head = connection.read_until("event: first");
    EXPECT_EQ(head.find("event: second"), std::string::npos)
        << "the second event cannot be on the wire before the handler produced it";
    first_seen.store(true, std::memory_order_release);

    const std::string rest = connection.read_until("event: second");
    EXPECT_NE(rest.find("event: second"), std::string::npos) << rest;
}

// A HEAD answer names the framing a GET would have used and sends none of it. The connection
// has to stay usable: a body byte here would be read as the head of the next response.
TEST_F(HttpStreamResponseTest, SuppressesTheBodyForHeadAndKeepsTheConnection) {
    RawConnection connection{server_.port()};
    ASSERT_TRUE(connection.ok());
    ASSERT_TRUE(
        connection.send("HEAD /events HTTP/1.1\r\nHost: x\r\n\r\n"
                        "GET /plain HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"));

    const std::string response = connection.read_to_close();
    EXPECT_NE(response.find("Transfer-Encoding: chunked\r\n"), std::string::npos) << response;
    EXPECT_EQ(response.find("event: one"), std::string::npos)
        << "a HEAD answer has no body, not even the chunk that would end it";
    EXPECT_NE(response.find("\r\n\r\nplain"), std::string::npos)
        << "the next answer must start where the HEAD answer ended: " << response;
}

// A handler that answers nothing has not answered. Without this the peer would wait for a head
// that is never coming, so the connection gives it a status instead.
TEST_F(HttpStreamResponseTest, AnswersForAHandlerThatWroteNothing) {
    ASSERT_TRUE(server_
                    .route_stream(HttpMethod::GET, "/silent",
                                  [](const HttpRequest&, HttpStream&) { return Expected<void>{}; })
                    .has_value());
    RawConnection connection{server_.port()};
    ASSERT_TRUE(connection.ok());
    ASSERT_TRUE(connection.send("GET /silent HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"));

    const std::string response = connection.read_to_close();
    EXPECT_NE(response.find("HTTP/1.1 500 Internal Server Error\r\n"), std::string::npos)
        << response;
}

// One entry per (method, path) pair, whichever kind of handler writes it: two handlers on one
// pair would be an overwrite nobody asked for.
TEST_F(HttpStreamResponseTest, RefusesASecondHandlerOnTheSamePair) {
    auto streaming = [](const HttpRequest&, HttpStream& stream) {
        return stream.start(codes::OK, "text/plain");
    };
    EXPECT_FALSE(server_.route_stream(HttpMethod::GET, "/plain", streaming).has_value());
    EXPECT_FALSE(server_
                     .route(HttpMethod::GET, "/events",
                            [](const HttpRequest&) { return tinyrpc::http::HttpResponse{}; })
                     .has_value());
    EXPECT_TRUE(server_.route_stream(HttpMethod::HEAD, "/events", streaming).has_value())
        << "another verb on the same path is a different entry";
}

}  // namespace
