#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http/http_client.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"
#include "tinyrpc/net/default_reactor.hpp"

#include <gtest/gtest.h>
#include <string>
#include <thread>

namespace {

namespace codes = tinyrpc::http::codes;

using tinyrpc::DefaultReactor;
using tinyrpc::http::HttpClient;
using tinyrpc::http::HttpMethod;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::HttpServer;

// A bodyless status is not "a status whose body happens to be empty": 204, 205 and 304 put
// no content bytes on the wire at all, and 204 and 304 name no length that would make a
// client wait for them. The client is the judge here -- it reads what the headers promise,
// so a length the server never sent shows up as a timeout, and a stray body byte shows up as
// a broken follow-up request on the reused connection.
class HttpBodylessTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        (void)server_.route(HttpMethod::GET, "/no-content", [](const HttpRequest&) {
            HttpResponse response;
            response.status = codes::NO_CONTENT;
            // A handler that fills in a body anyway must still not get it onto the wire.
            response.body = "ignored";
            return response;
        });
        (void)server_.route(HttpMethod::GET, "/not-modified", [](const HttpRequest&) {
            HttpResponse response;
            response.status = codes::NOT_MODIFIED;
            response.body = "ignored";
            return response;
        });
        (void)server_.route(HttpMethod::GET, "/reset-content", [](const HttpRequest&) {
            HttpResponse response;
            response.status = codes::RESET_CONTENT;
            response.body = "ignored";
            return response;
        });
        (void)server_.route(HttpMethod::GET, "/plain", [](const HttpRequest&) {
            HttpResponse response;
            response.body = "hello";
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

TEST_F(HttpBodylessTest, AnswersNoContentWithoutALengthOrAType) {
    HttpClient connection("127.0.0.1", server_.port());
    const auto response = connection.get("/no-content");
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response->status, codes::NO_CONTENT.code);
    EXPECT_TRUE(response->body.empty());
    EXPECT_EQ(response->header("content-length"), nullptr);
    EXPECT_EQ(response->header("content-type"), nullptr);
}

TEST_F(HttpBodylessTest, AnswersNotModifiedWithoutALengthOrAType) {
    HttpClient connection("127.0.0.1", server_.port());
    const auto response = connection.get("/not-modified");
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response->status, codes::NOT_MODIFIED.code);
    EXPECT_TRUE(response->body.empty());
    EXPECT_EQ(response->header("content-length"), nullptr);
    EXPECT_EQ(response->header("content-type"), nullptr);
}

// 205 is the odd one: bodyless, but it has to name the zero length so a client on a reused
// connection knows the message ends at the headers instead of waiting for bytes.
TEST_F(HttpBodylessTest, AdvertisesZeroLengthOnResetContent) {
    HttpClient connection("127.0.0.1", server_.port());
    const auto response = connection.get("/reset-content");
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response->status, codes::RESET_CONTENT.code);
    EXPECT_EQ(response->reason_phrase, "Reset Content");
    EXPECT_TRUE(response->body.empty());
    const std::string* content_length = response->header("content-length");
    ASSERT_NE(content_length, nullptr);
    EXPECT_EQ(*content_length, "0");
    EXPECT_EQ(response->header("content-type"), nullptr);
}

// HEAD keeps the Content-Length of the body it describes; dropping it would tell the client
// nothing about the entity a GET would return.
TEST_F(HttpBodylessTest, DescribesTheBodyAHeadRequestDoesNotSend) {
    HttpClient connection("127.0.0.1", server_.port());
    const auto response = connection.head("/plain");
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response->status, codes::OK.code);
    EXPECT_TRUE(response->body.empty());
    const std::string* content_length = response->header("content-length");
    ASSERT_NE(content_length, nullptr);
    EXPECT_EQ(*content_length, "5");
    EXPECT_NE(response->header("content-type"), nullptr);
}

// Framing has to survive reuse: a bodyless answer that left bytes behind would be read as
// the head of the next response, so the follow-up request is the assertion.
TEST_F(HttpBodylessTest, KeepsTheConnectionUsableAfterABodylessAnswer) {
    HttpClient connection("127.0.0.1", server_.port());
    for (const char* path : {"/no-content", "/not-modified", "/reset-content"}) {
        const auto bodyless = connection.get(path);
        ASSERT_TRUE(bodyless.has_value())
            << path << ": " << std::string(tinyrpc::to_string(bodyless.error()));
        const auto plain = connection.get("/plain");
        ASSERT_TRUE(plain.has_value())
            << path << ": " << std::string(tinyrpc::to_string(plain.error()));
        EXPECT_EQ(plain->status, codes::OK.code);
        EXPECT_EQ(plain->body, "hello");
    }
}

}  // namespace
