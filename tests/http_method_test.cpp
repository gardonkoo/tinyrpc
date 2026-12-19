#include <gtest/gtest.h>

#include <string>
#include <string_view>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::http {
namespace {

BufferView view_of(const std::string& text) {
    return BufferView(std::string_view(text));
}

TEST(HttpMethodTest, StandardConstantsCarryTheirExactTokens) {
    EXPECT_TRUE(HttpMethod::GET.token == "GET");
    EXPECT_TRUE(HttpMethod::HEAD.token == "HEAD");
    EXPECT_TRUE(HttpMethod::POST.token == "POST");
    EXPECT_TRUE(HttpMethod::PUT.token == "PUT");
    EXPECT_TRUE(HttpMethod::PATCH.token == "PATCH");
    EXPECT_TRUE(HttpMethod::DEL.token == "DELETE");
    EXPECT_TRUE(HttpMethod::OPTIONS.token == "OPTIONS");
    EXPECT_TRUE(HttpMethod::TRACE.token == "TRACE");
    EXPECT_TRUE(HttpMethod::CONNECT.token == "CONNECT");
}

TEST(HttpMethodTest, KnownCoversTheStandardNineOnly) {
    EXPECT_TRUE(HttpMethod::GET.known());
    EXPECT_TRUE(HttpMethod::HEAD.known());
    EXPECT_TRUE(HttpMethod::CONNECT.known());
    // An extension token stays routable but is not a standard method.
    EXPECT_FALSE(HttpMethod("PROPFIND").known());
    EXPECT_FALSE(HttpMethod("PURGE").known());
    EXPECT_FALSE(HttpMethod("X-CUSTOM").known());
    // Method tokens are case-sensitive.
    EXPECT_FALSE(HttpMethod("get").known());
    EXPECT_FALSE(HttpMethod().known());
}

TEST(HttpMethodTest, EqualityComparesTokensAsBytes) {
    EXPECT_TRUE(HttpMethod::PUT == HttpMethod("PUT"));
    EXPECT_TRUE(HttpMethod::PUT != HttpMethod("put"));
    EXPECT_TRUE(HttpMethod::GET != HttpMethod::POST);
    EXPECT_TRUE(HttpMethod() == HttpMethod(std::string_view()));
}

TEST(HttpMethodTest, ParserCarriesAnExtensionMethod) {
    const std::string wire = "PROPFIND /v1/items?page=2 HTTP/1.1\r\nHost: example\r\n\r\n";
    const auto parsed = parse_http_request(view_of(wire));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_TRUE(parsed->method.token == "PROPFIND");
    EXPECT_FALSE(parsed->method.known());
    EXPECT_TRUE(parsed->path == "/v1/items");
    EXPECT_TRUE(parsed->query == "page=2");
}

TEST(HttpMethodTest, ParserAcceptsHeadWithoutABody) {
    const std::string wire = "HEAD /health HTTP/1.1\r\nHost: example\r\n\r\n";
    const auto parsed = parse_http_request(view_of(wire));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_TRUE(parsed->method == HttpMethod::HEAD);
    EXPECT_TRUE(parsed->body.empty());
    EXPECT_EQ(parsed->encoded_size, wire.size());
}

TEST(HttpMethodTest, ParserRejectsAnEmptyMethod) {
    const std::string wire = " /health HTTP/1.1\r\nHost: example\r\n\r\n";
    const auto parsed = parse_http_request(view_of(wire));
    ASSERT_FALSE(parsed.has_value());
    EXPECT_TRUE(parsed.error() == ErrorCode::HTTP_MALFORMED_REQUEST);
}

TEST(HttpMethodTest, ParserKeepsAMethodTokenVerbatim) {
    const std::string wire = "X-CUSTOM /x HTTP/1.1\r\nHost: example\r\n\r\n";
    const auto parsed = parse_http_request(view_of(wire));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_TRUE(parsed->method.token == "X-CUSTOM");
}

}  // namespace
}  // namespace tinyrpc::http
