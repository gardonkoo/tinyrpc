#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"

#include <poll.h>
#include <sys/socket.h>

#include <cerrno>
#include <chrono>
#include <string>
#include <string_view>
#include <thread>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/net/epoll_reactor.hpp"
#include "tinyrpc/net/socket.hpp"

namespace {

using tinyrpc::EpollReactor;
using tinyrpc::Expected;
using tinyrpc::FdGuard;
using tinyrpc::http::HttpMethod;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::HttpServer;

bool write_all(int fd, std::string_view data) {
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t sent = ::send(fd, data.data() + offset, data.size() - offset, MSG_NOSIGNAL);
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
            if (::poll(&pending, 1, 1000) <= 0) {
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

// Reads one full HTTP response. On peer EOF before a complete body the result
// is flagged with eof = true.
HttpReply read_reply(int fd, int timeout_ms = 1000) {
    HttpReply result;
    std::string buffer;

    auto poll_read = [&]() -> bool {
        pollfd pending{};
        pending.fd = fd;
        pending.events = POLLIN;
        if (::poll(&pending, 1, timeout_ms) <= 0) {
            return false;
        }
        char chunk[2048];
        const ssize_t received = ::recv(fd, chunk, sizeof(chunk), 0);
        if (received == 0) {
            result.eof = true;
            return false;
        }
        if (received < 0) {
            if (errno == EINTR) {
                return true;
            }
            return false;
        }
        buffer.append(chunk, static_cast<std::size_t>(received));
        return true;
    };

    while (buffer.find("\r\n\r\n") == std::string::npos) {
        if (!poll_read()) {
            return result;
        }
    }

    const std::size_t head_end = buffer.find("\r\n\r\n");
    const std::string headers = buffer.substr(0, head_end);

    const std::size_t first_space = headers.find(' ');
    const std::size_t second_space = headers.find(' ', first_space + 1);
    if (first_space != std::string::npos && second_space != std::string::npos) {
        result.status = std::stoi(headers.substr(first_space + 1, second_space - first_space - 1));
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
    while (buffer.size() < body_start + content_length) {
        if (!poll_read()) {
            return result;
        }
    }
    result.body = buffer.substr(body_start, content_length);
    return result;
}

bool wait_eof(int fd, int timeout_ms) {
    pollfd pending{};
    pending.fd = fd;
    pending.events = POLLIN;
    const int step = 50;
    int waited = 0;
    while (waited < timeout_ms) {
        if (::poll(&pending, 1, step) > 0) {
            char byte = 0;
            const ssize_t received = ::recv(fd, &byte, 1, 0);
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
        server_.route(HttpMethod::GET, "/alpha", [](const HttpRequest&) {
            HttpResponse response;
            response.body = "alpha-body";
            return response;
        });
        server_.route(HttpMethod::GET, "/beta", [](const HttpRequest&) {
            HttpResponse response;
            response.body = "beta-body";
            return response;
        });
        server_.route(HttpMethod::POST, "/alpha", [](const HttpRequest& request) {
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

    EpollReactor reactor_;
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

}  // namespace
