#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::HttpTargetForm;
using tinyrpc::http::parse_http_request;
using tinyrpc::http::trim;
namespace codes = tinyrpc::http::codes;

tinyrpc::Expected<HttpRequest> parse(std::string_view text) {
    return parse_http_request(tinyrpc::BufferView(text));
}

struct Rejection {
    std::string text;
    ErrorCode expected;
};

TEST(HttpMessageTest, ParsesARequestWithAQuery) {
    const auto parsed = parse("GET /items?id=7 HTTP/1.1\r\nHost: localhost\r\n\r\n");
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->method, tinyrpc::http::HttpMethod::GET);
    EXPECT_EQ(parsed->path, "/items");
    EXPECT_EQ(parsed->query, "id=7");
    EXPECT_EQ(parsed->minor_version, 1);
    ASSERT_NE(parsed->header("host"), nullptr);
    EXPECT_EQ(*parsed->header("host"), "localhost");
}

TEST(HttpMessageTest, KeepsTheConnectionWhenThePeerAsks) {
    const auto keep = parse("GET / HTTP/1.0\r\nConnection: Keep-Alive\r\n\r\n");
    ASSERT_TRUE(keep.has_value());
    EXPECT_TRUE(keep->keep_alive());

    const auto close = parse("GET / HTTP/1.1\r\nConnection: close\r\n\r\n");
    ASSERT_TRUE(close.has_value());
    EXPECT_FALSE(close->keep_alive());

    const auto defaulted = parse("GET / HTTP/1.0\r\n\r\n");
    ASSERT_TRUE(defaulted.has_value());
    EXPECT_FALSE(defaulted->keep_alive());
}

TEST(HttpMessageTest, SerializesTheVersionItWasGiven) {
    HttpResponse response;
    response.status = codes::OK;
    response.body = "ok";

    const std::string http10 = response.serialize(0, false);
    EXPECT_EQ(http10.substr(0, 17), "HTTP/1.0 200 OK\r\n");

    const std::string http11 = response.serialize(1, false);
    EXPECT_EQ(http11.substr(0, 17), "HTTP/1.1 200 OK\r\n");
}

TEST(HttpMessageTest, OmitsTheBodyWhenTheResponseHasNone) {
    HttpResponse head;
    head.status = codes::OK;
    head.body = "would-be";
    const std::string head_wire = head.serialize(1, false, false);
    EXPECT_NE(head_wire.find("Content-Length: 8\r\n"), std::string::npos);
    EXPECT_EQ(head_wire.substr(head_wire.find("\r\n\r\n")), "\r\n\r\n");

    // 204 and 304 carry no body even when the caller asks for one, and neither may name
    // a length or a type: there is no content to describe, so a length would only make a
    // client wait for bytes that never come.
    HttpResponse no_content;
    no_content.status = codes::NO_CONTENT;
    no_content.body = "ignored";
    const std::string no_content_wire = no_content.serialize(1, false, true);
    EXPECT_EQ(no_content_wire.substr(no_content_wire.find("\r\n\r\n")), "\r\n\r\n");
    EXPECT_EQ(no_content_wire.find("Content-Length"), std::string::npos);
    EXPECT_EQ(no_content_wire.find("Content-Type"), std::string::npos);

    HttpResponse not_modified;
    not_modified.status = codes::NOT_MODIFIED;
    not_modified.body = "ignored";
    const std::string not_modified_wire = not_modified.serialize(1, false, true);
    EXPECT_EQ(not_modified_wire.substr(not_modified_wire.find("\r\n\r\n")), "\r\n\r\n");
    EXPECT_EQ(not_modified_wire.find("Content-Length"), std::string::npos);
    EXPECT_EQ(not_modified_wire.find("Content-Type"), std::string::npos);
}

// 205 is bodyless too, but it has to advertise the zero length: a client on a reused
// connection that sees no length would read the next response as this one's body.
TEST(HttpMessageTest, ResetContentAdvertisesZeroLength) {
    HttpResponse reset;
    reset.status = codes::RESET_CONTENT;
    reset.body = "ignored";
    const std::string wire = reset.serialize(1, true);
    EXPECT_NE(wire.find("HTTP/1.1 205 Reset Content\r\n"), std::string::npos);
    EXPECT_NE(wire.find("Content-Length: 0\r\n"), std::string::npos);
    EXPECT_EQ(wire.find("Content-Type"), std::string::npos);
    EXPECT_EQ(wire.substr(wire.find("\r\n\r\n")), "\r\n\r\n");
}

TEST(HttpMessageTest, DropsAHeaderThatWouldInjectALine) {
    HttpResponse response;
    response.status = codes::OK;
    response.headers.emplace_back("X-Good", "1");
    response.headers.emplace_back("X-Smuggle", "a\r\nX-Injected: 1");
    response.headers.emplace_back("Bad Name", "2");

    const std::string wire = response.serialize(1, false);
    EXPECT_NE(wire.find("X-Good: 1\r\n"), std::string::npos);
    EXPECT_EQ(wire.find("X-Injected"), std::string::npos);
    EXPECT_EQ(wire.find("Bad Name"), std::string::npos);
}

TEST(HttpMessageTest, RedirectCarriesTheLocationHeader) {
    const HttpResponse response = HttpResponse::redirect(codes::FOUND, "/next");
    EXPECT_EQ(response.status, codes::FOUND);

    const std::string wire = response.serialize(1, true);
    EXPECT_EQ(wire.substr(0, 20), "HTTP/1.1 302 Found\r\n");
    EXPECT_NE(wire.find("Location: /next\r\n"), std::string::npos);
    EXPECT_NE(wire.find("Content-Length: 0\r\n"), std::string::npos);
}

TEST(HttpMessageTest, ReasonPhraseCoversTheCodesItEmits) {
    // Every code the table names, with the phrase it has to answer. A code missing here
    // is one the status line would carry without a reason.
    const std::pair<int, std::string_view> phrases[] = {
        {100, "Continue"},
        {101, "Switching Protocols"},
        {200, "OK"},
        {201, "Created"},
        {202, "Accepted"},
        {203, "Non-Authoritative Information"},
        {204, "No Content"},
        {205, "Reset Content"},
        {206, "Partial Content"},
        {300, "Multiple Choices"},
        {301, "Moved Permanently"},
        {302, "Found"},
        {303, "See Other"},
        {304, "Not Modified"},
        {307, "Temporary Redirect"},
        {308, "Permanent Redirect"},
        {400, "Bad Request"},
        {401, "Unauthorized"},
        {403, "Forbidden"},
        {404, "Not Found"},
        {405, "Method Not Allowed"},
        {408, "Request Timeout"},
        {409, "Conflict"},
        {410, "Gone"},
        {411, "Length Required"},
        {413, "Payload Too Large"},
        {414, "URI Too Long"},
        {415, "Unsupported Media Type"},
        {426, "Upgrade Required"},
        {428, "Precondition Required"},
        {429, "Too Many Requests"},
        {431, "Request Header Fields Too Large"},
        {500, "Internal Server Error"},
        {501, "Not Implemented"},
        {502, "Bad Gateway"},
        {503, "Service Unavailable"},
        {504, "Gateway Timeout"},
        {505, "HTTP Version Not Supported"},
    };
    for (const auto& [code, phrase] : phrases) {
        EXPECT_EQ(HttpResponse::reason_phrase(code), phrase) << "status " << code;
    }
    // An unregistered code has no phrase, which is legal on the wire.
    EXPECT_TRUE(HttpResponse::reason_phrase(599).empty());
}

TEST(HttpMessageTest, RejectsHeadersThatAreNotTokensOrCarryControlBytes) {
    // The name is a token: no leading space, no internal separator.
    EXPECT_EQ(parse("GET / HTTP/1.1\r\n Foo: 1\r\n\r\n").error(),
              ErrorCode::HTTP_MALFORMED_REQUEST);
    EXPECT_EQ(parse("GET / HTTP/1.1\r\nFo o: 1\r\n\r\n").error(),
              ErrorCode::HTTP_MALFORMED_REQUEST);
    EXPECT_EQ(parse("GET / HTTP/1.1\r\nFo(o): 1\r\n\r\n").error(),
              ErrorCode::HTTP_MALFORMED_REQUEST);

    // A control byte in the value is neither a truncation nor a continuation.
    const std::string control_value = std::string("GET / HTTP/1.1\r\nX-Pad: a\x01") + "b\r\n\r\n";
    EXPECT_EQ(parse(control_value).error(), ErrorCode::HTTP_MALFORMED_REQUEST);

    // A UTF-8 byte is not a tchar either, so a name carrying one is not a token.
    EXPECT_EQ(parse(std::string("GET / HTTP/1.1\r\nX-Tr\xc3\xa9: 1\r\n\r\n")).error(),
              ErrorCode::HTTP_MALFORMED_REQUEST);

    // Tab and obs-text inside a value are legal, and so is padding around it.
    const std::string legal_value =
        std::string("GET / HTTP/1.1\r\nX-Pad:  a\tb\xc3\xa9  ") + "\r\n\r\n";
    const auto ok = parse(legal_value);
    ASSERT_TRUE(ok.has_value());
    ASSERT_NE(ok->header("x-pad"), nullptr);
    EXPECT_EQ(*ok->header("x-pad"), "a\tb\xc3\xa9");
}

TEST(HttpMessageTest, ClassifiesTheRequestTarget) {
    const auto origin = parse("GET /items?id=7 HTTP/1.1\r\n\r\n");
    ASSERT_TRUE(origin.has_value());
    EXPECT_EQ(origin->target_form, HttpTargetForm::ORIGIN_FORM);
    EXPECT_EQ(origin->path, "/items");
    EXPECT_EQ(origin->query, "id=7");
    EXPECT_TRUE(origin->authority.empty());

    const auto absolute = parse("GET http://example.com:8080/a?b=1 HTTP/1.1\r\n\r\n");
    ASSERT_TRUE(absolute.has_value());
    EXPECT_EQ(absolute->target_form, HttpTargetForm::ABSOLUTE_FORM);
    EXPECT_EQ(absolute->authority, "example.com:8080");
    EXPECT_EQ(absolute->path, "/a");
    EXPECT_EQ(absolute->query, "b=1");

    // An absolute target with no path means `/`, and https is spelled as one prefix.
    const auto bare = parse("GET https://example.com HTTP/1.1\r\n\r\n");
    ASSERT_TRUE(bare.has_value());
    EXPECT_EQ(bare->target_form, HttpTargetForm::ABSOLUTE_FORM);
    EXPECT_EQ(bare->authority, "example.com");
    EXPECT_EQ(bare->path, "/");

    const auto authority = parse("CONNECT example.com:443 HTTP/1.1\r\n\r\n");
    ASSERT_TRUE(authority.has_value());
    EXPECT_EQ(authority->target_form, HttpTargetForm::AUTHORITY_FORM);
    EXPECT_EQ(authority->authority, "example.com:443");
    EXPECT_TRUE(authority->path.empty());

    const auto asterisk = parse("OPTIONS * HTTP/1.1\r\n\r\n");
    ASSERT_TRUE(asterisk.has_value());
    EXPECT_EQ(asterisk->target_form, HttpTargetForm::ASTERISK_FORM);
    EXPECT_EQ(asterisk->path, "*");

    // A bare word fits none of the four forms.
    EXPECT_EQ(parse("GET metrics HTTP/1.1\r\n\r\n").error(), ErrorCode::HTTP_MALFORMED_REQUEST);
}

TEST(HttpMessageTest, HonoursAConfiguredLimitSet) {
    // A tightened set rejects what the defaults accept, which is what makes these bounds
    // a deployment decision rather than a compile time one.
    tinyrpc::http::HttpLimits tight;
    tight.max_header_count = 1;
    tight.max_body_size = 4;
    tight.max_request_line_length = 16;

    const auto too_many =
        parse_http_request(tinyrpc::BufferView("GET / HTTP/1.1\r\nA: 1\r\nB: 2\r\n\r\n"), tight);
    EXPECT_EQ(too_many.error(), ErrorCode::HTTP_TOO_MANY_HEADERS);

    const auto too_large = parse_http_request(
        tinyrpc::BufferView("POST / HTTP/1.1\r\nContent-Length: 5\r\n\r\nabcde"), tight);
    EXPECT_EQ(too_large.error(), ErrorCode::HTTP_BODY_TOO_LARGE);

    const auto too_long =
        parse_http_request(tinyrpc::BufferView("GET /aaaaaaaaaaaaaaaa HTTP/1.1\r\n\r\n"), tight);
    EXPECT_EQ(too_long.error(), ErrorCode::HTTP_MALFORMED_REQUEST);

    // The same shapes parse once the defaults are back, so the limits above are the only
    // reason the three calls failed.
    EXPECT_TRUE(parse("GET / HTTP/1.1\r\nA: 1\r\nB: 2\r\n\r\n").has_value());
    EXPECT_TRUE(parse("POST / HTTP/1.1\r\nContent-Length: 5\r\n\r\nabcde").has_value());
}

TEST(HttpMessageTest, ReportsWhyItCannotParseARequest) {
    std::string oversized(static_cast<std::size_t>(tinyrpc::HTTP_MAX_HEADER_SIZE) + 1, 'a');
    std::string long_line(static_cast<std::size_t>(tinyrpc::HTTP_MAX_REQUEST_LINE_LENGTH) + 1, 'a');
    const std::string many_headers = [&] {
        std::string text = "GET / HTTP/1.1\r\n";
        for (std::size_t i = 0; i <= tinyrpc::HTTP_MAX_HEADER_COUNT; ++i) {
            text += "X-Pad: 1\r\n";
        }
        return text + "\r\n";
    }();

    const std::vector<Rejection> rejections{
        {oversized, ErrorCode::HTTP_HEADER_TOO_LARGE},
        {"GET / HTTP/1.1", ErrorCode::TRUNCATED},
        {"GET " + long_line + " HTTP/1.1\r\n\r\n", ErrorCode::HTTP_MALFORMED_REQUEST},
        {"GET\r\n\r\n", ErrorCode::HTTP_MALFORMED_REQUEST},
        {"GET /\r\n\r\n", ErrorCode::HTTP_MALFORMED_REQUEST},
        {" / HTTP/1.1\r\n\r\n", ErrorCode::HTTP_MALFORMED_REQUEST},
        {"GET items HTTP/1.1\r\n\r\n", ErrorCode::HTTP_MALFORMED_REQUEST},
        {"GET / HTTP/2.0\r\n\r\n", ErrorCode::HTTP_MALFORMED_REQUEST},
        {"GET / HTTP/1.2\r\n\r\n", ErrorCode::HTTP_MALFORMED_REQUEST},
        {"GET / HTTP/1.1x\r\n\r\n", ErrorCode::HTTP_MALFORMED_REQUEST},
        {"GET / http/1.1\r\n\r\n", ErrorCode::HTTP_MALFORMED_REQUEST},
        {many_headers, ErrorCode::HTTP_TOO_MANY_HEADERS},
        {"GET / HTTP/1.1\r\nNoColon\r\n\r\n", ErrorCode::HTTP_MALFORMED_REQUEST},
        {"GET / HTTP/1.1\r\n: empty-name\r\n\r\n", ErrorCode::HTTP_MALFORMED_REQUEST},
        // A transfer coding this server does not implement is a version of the protocol it
        // does not speak (501), not a malformed request; a chunked body with no chunk bytes
        // yet is a prefix, not an error; and both framings at once is the shape request
        // smuggling is built on, so it stays a 400.
        {"GET / HTTP/1.1\r\nTransfer-Encoding: gzip\r\n\r\n", ErrorCode::HTTP_PROTOCOL_UNSUPPORTED},
        {"GET / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n", ErrorCode::TRUNCATED},
        {"GET / HTTP/1.1\r\nTransfer-Encoding: chunked\r\nContent-Length: 5\r\n\r\n",
         ErrorCode::HTTP_MALFORMED_REQUEST},
        {"GET / HTTP/1.1\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\nabcd",
         ErrorCode::HTTP_MALFORMED_REQUEST},
        {"GET / HTTP/1.1\r\nContent-Length: \r\n\r\n", ErrorCode::HTTP_MALFORMED_REQUEST},
        {"GET / HTTP/1.1\r\nContent-Length: 12x\r\n\r\n", ErrorCode::HTTP_MALFORMED_REQUEST},
        {"GET / HTTP/1.1\r\nContent-Length: 65537\r\n\r\n", ErrorCode::HTTP_BODY_TOO_LARGE},
        {"POST / HTTP/1.1\r\nContent-Length: 4\r\n\r\nab", ErrorCode::TRUNCATED},
    };
    for (const Rejection& rejection : rejections) {
        SCOPED_TRACE(rejection.text.substr(0, 40));
        const auto parsed = parse(rejection.text);
        ASSERT_FALSE(parsed.has_value());
        EXPECT_EQ(parsed.error(), rejection.expected);
    }
}

TEST(HttpMessageTest, ReadsTheBodyItWasPromised) {
    const auto parsed = parse("POST /submit HTTP/1.0\r\nContent-Length: 5\r\n\r\nhello");
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->method, tinyrpc::http::HttpMethod::POST);
    EXPECT_EQ(parsed->body, "hello");
    EXPECT_EQ(parsed->encoded_size, std::string_view("POST /submit HTTP/1.0\r\n"
                                                     "Content-Length: 5\r\n\r\nhello")
                                        .size());
}

TEST(HttpMessageTest, TrimsSurroundingBlanksOnly) {
    EXPECT_EQ(trim("  value  "), "value");
    EXPECT_EQ(trim("\tvalue\t"), "value");
    EXPECT_EQ(trim("   "), "");
    EXPECT_EQ(trim("a b"), "a b");
}

TEST(HttpMessageTest, NamesEveryStatusItEmits) {
    EXPECT_EQ(HttpResponse::reason_phrase(200), "OK");
    EXPECT_EQ(HttpResponse::reason_phrase(204), "No Content");
    EXPECT_EQ(HttpResponse::reason_phrase(400), "Bad Request");
    EXPECT_EQ(HttpResponse::reason_phrase(401), "Unauthorized");
    EXPECT_EQ(HttpResponse::reason_phrase(404), "Not Found");
    EXPECT_EQ(HttpResponse::reason_phrase(405), "Method Not Allowed");
    EXPECT_EQ(HttpResponse::reason_phrase(413), "Payload Too Large");
    EXPECT_EQ(HttpResponse::reason_phrase(431), "Request Header Fields Too Large");
    EXPECT_EQ(HttpResponse::reason_phrase(500), "Internal Server Error");
    // An unregistered code has no phrase, which is legal: the status code is what a
    // client reads, and the reason is advisory.
    EXPECT_TRUE(HttpResponse::reason_phrase(599).empty());
}

TEST(HttpMessageTest, SerialisesTheResponseThePeerExpects) {
    HttpResponse response;
    response.status = codes::NO_CONTENT;
    response.headers.emplace_back("X-Trace", "abc");
    const std::string serialized = response.serialize(0, true);
    EXPECT_EQ(serialized.substr(0, std::string_view("HTTP/1.0 204 No Content").size()),
              "HTTP/1.0 204 No Content");
    EXPECT_NE(serialized.find("Connection: keep-alive\r\n"), std::string::npos);
    EXPECT_NE(serialized.find("X-Trace: abc\r\n"), std::string::npos);
}

}  // namespace
