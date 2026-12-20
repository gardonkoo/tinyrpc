#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http/http_client.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"
#include "tinyrpc/net/default_reactor.hpp"

#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <thread>
#include <utility>

namespace {

using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::http::HttpClient;
using tinyrpc::http::HttpClientOptions;
using tinyrpc::http::HttpMethod;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::HttpServer;

HttpResponse text_response(std::string body) {
    HttpResponse response;
    response.body = std::move(body);
    return response;
}

// A server whose table exists to be interrogated: two methods on one path, a path that
// only GET answers, and one explicit HEAD route that has to win over the GET fallback on
// the same path.
class HttpServerRouteTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        ASSERT_TRUE(server_
                        .route(HttpMethod::GET, "/resource",
                               [](const HttpRequest&) { return text_response("get-body"); })
                        .has_value());
        ASSERT_TRUE(server_
                        .route(HttpMethod::POST, "/resource",
                               [](const HttpRequest&) { return text_response("post-body"); })
                        .has_value());
        ASSERT_TRUE(server_
                        .route(HttpMethod::GET, "/explicit-head",
                               [](const HttpRequest&) {
                                   HttpResponse response = text_response("get-body");
                                   response.headers.emplace_back("X-Route", "get");
                                   return response;
                               })
                        .has_value());
        ASSERT_TRUE(server_
                        .route(HttpMethod::HEAD, "/explicit-head",
                               [](const HttpRequest&) {
                                   HttpResponse response;
                                   response.headers.emplace_back("X-Route", "head");
                                   return response;
                               })
                        .has_value());
        ASSERT_TRUE(server_.start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
        client_ = std::make_unique<HttpClient>("127.0.0.1", server_.port(),
                                               HttpClientOptions{200, 500, 500});
    }

    void TearDown() override {
        client_.reset();
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_.stop();
    }

    DefaultReactor reactor_;
    HttpServer server_{reactor_};
    std::thread loop_;
    std::unique_ptr<HttpClient> client_;
};

// HEAD is the GET answer without the body: the headers a client caches for the resource
// have to survive, and `Content-Length` is the length of the body the GET would have sent.
TEST_F(HttpServerRouteTest, AnswersHeadWithTheGetRouteAndNoBody) {
    const auto get_response = client_->get("/resource");
    ASSERT_TRUE(get_response.has_value()) << tinyrpc::to_string(get_response.error());
    const auto head_response = client_->head("/resource");
    ASSERT_TRUE(head_response.has_value()) << tinyrpc::to_string(head_response.error());

    EXPECT_EQ(head_response->status, 200);
    EXPECT_TRUE(head_response->body.empty());
    const std::string* get_length = get_response->header("content-length");
    const std::string* head_length = head_response->header("content-length");
    ASSERT_NE(get_length, nullptr);
    ASSERT_NE(head_length, nullptr);
    EXPECT_EQ(*head_length, *get_length);
    EXPECT_EQ(*head_length, std::to_string(get_response->body.size()));
}

// A registered HEAD route answers for itself instead of borrowing the GET one.
TEST_F(HttpServerRouteTest, PrefersAnExplicitHeadRoute) {
    const auto get_response = client_->get("/explicit-head");
    ASSERT_TRUE(get_response.has_value()) << tinyrpc::to_string(get_response.error());
    const auto head_response = client_->head("/explicit-head");
    ASSERT_TRUE(head_response.has_value()) << tinyrpc::to_string(head_response.error());

    const std::string* get_route = get_response->header("x-route");
    const std::string* head_route = head_response->header("x-route");
    ASSERT_NE(get_route, nullptr);
    ASSERT_NE(head_route, nullptr);
    EXPECT_EQ(*get_route, "get");
    EXPECT_EQ(*head_route, "head");
}

// OPTIONS is answered without being registered, and it names the methods this path has.
TEST_F(HttpServerRouteTest, AnswersOptionsWithAllow) {
    const auto response = client_->options("/resource");
    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());

    EXPECT_EQ(response->status, 200);
    EXPECT_TRUE(response->body.empty());
    const std::string* allow = response->header("allow");
    ASSERT_NE(allow, nullptr);
    EXPECT_EQ(*allow, "GET, HEAD, POST, OPTIONS");
}

// `OPTIONS *` asks about the server, not a path: the answer is the union over every route,
// which is what a proxy probing the origin wants.
TEST_F(HttpServerRouteTest, AnswersAsteriskOptionsWithEveryRegisteredMethod) {
    const auto response = client_->options("*");
    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());

    EXPECT_EQ(response->status, 200);
    const std::string* allow = response->header("allow");
    ASSERT_NE(allow, nullptr);
    EXPECT_EQ(*allow, "GET, HEAD, POST, OPTIONS");
}

// A path that exists under other methods is a 405 naming them, not a 404 that hides them.
TEST_F(HttpServerRouteTest, NamesTheAllowedMethodsOn405) {
    const auto response = client_->del("/resource");
    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());

    EXPECT_EQ(response->status, 405);
    const std::string* allow = response->header("allow");
    ASSERT_NE(allow, nullptr);
    EXPECT_EQ(*allow, "GET, HEAD, POST, OPTIONS");
}

// An unknown path stays a 404 on every method, and the HEAD one carries no body.
TEST_F(HttpServerRouteTest, KeepsAnUnknownPathAt404) {
    const auto get_response = client_->get("/missing");
    ASSERT_TRUE(get_response.has_value()) << tinyrpc::to_string(get_response.error());
    EXPECT_EQ(get_response->status, 404);

    const auto head_response = client_->head("/missing");
    ASSERT_TRUE(head_response.has_value()) << tinyrpc::to_string(head_response.error());
    EXPECT_EQ(head_response->status, 404);
    EXPECT_TRUE(head_response->body.empty());
}

// A refusal has to leave the table alone: the first handler keeps answering.
TEST_F(HttpServerRouteTest, KeepsTheFirstHandlerWhenASecondIsRefused) {
    const auto duplicate = server_.route(
        HttpMethod::GET, "/resource", [](const HttpRequest&) { return text_response("shadow"); });
    ASSERT_FALSE(duplicate.has_value());
    EXPECT_EQ(duplicate.error(), ErrorCode::INVALID_ARGUMENT);

    const auto response = client_->get("/resource");
    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->body, "get-body");
}

// Every registration that cannot be honoured is refused, not folded into the table.
TEST(HttpServerRouteRegistrationTest, RefusesARouteItCannotHonour) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    HttpServer server{reactor};
    const HttpServer::Handler handler = [](const HttpRequest&) { return text_response("ok"); };

    EXPECT_EQ(server.route(HttpMethod::GET, "", handler).error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(server.route(HttpMethod::GET, "resource", handler).error(),
              ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(server.route(HttpMethod{}, "/resource", handler).error(),
              ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(server.route(HttpMethod::GET, "/resource", HttpServer::Handler{}).error(),
              ErrorCode::INVALID_ARGUMENT);
    ASSERT_TRUE(server.route(HttpMethod::GET, "/resource", handler).has_value());
    EXPECT_EQ(server.route(HttpMethod::GET, "/resource", handler).error(),
              ErrorCode::INVALID_ARGUMENT);
    // `*` is the asterisk-form target, not a path, and it is the one target allowed to skip
    // the leading slash.
    ASSERT_TRUE(server.route(HttpMethod::OPTIONS, "*", handler).has_value());
}

}  // namespace
