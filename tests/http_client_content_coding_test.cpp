// The client half of the coding story: what it tells a peer it accepts, and what it does with
// the answer. The two are one decision -- a coding is advertised because a decoder for it is
// present -- so these cases check both ends of the same field, and they check them against a
// real listener, because the bytes that matter are the ones that came off a socket.
#include "tinyrpc/http/http_client.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/compress/registry.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/default_reactor.hpp"

namespace tinyrpc::codec {
class Compressor;
}

namespace {

using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::codec::Compressor;
using tinyrpc::http::HttpClient;
using tinyrpc::http::HttpClientOptions;
using tinyrpc::http::HttpMethod;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::HttpServer;

// Repetitive prose: compresses well, and stays readable when a failure prints it.
std::string compressible_body(std::size_t size) {
    constexpr std::string_view kSentence =
        "the quick brown fox jumps over the lazy dog and keeps running through the field. ";
    std::string body;
    body.reserve(size + kSentence.size());
    while (body.size() < size) {
        body.append(kSentence);
    }
    body.resize(size);
    return body;
}

// One listener for every case. The routes differ in what a peer says about its own bytes, so an
// assertion about decoding is never also an assertion about routing.
class HttpClientContentCodingTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        compressor_ = tinyrpc::compress::make_compressor("gzip", 1);
        ASSERT_NE(compressor_, nullptr);

        HttpServer::Options options;
        options.content_coding.encoding = "gzip";
        options.content_coding.compressor = compressor_;
        server_ = std::make_unique<HttpServer>(reactor_, std::move(options));

        const std::string body = compressible_body(8192);
        ASSERT_TRUE(server_
                        ->route(HttpMethod::GET, "/packed",
                                [body](const HttpRequest&) {
                                    HttpResponse response;
                                    response.body = body;
                                    response.compressible = true;
                                    return response;
                                })
                        .has_value());
        // The same bytes from a handler that did not opt in: they leave as written even though
        // the caller advertised a coding.
        ASSERT_TRUE(server_
                        ->route(HttpMethod::GET, "/plain-big",
                                [body](const HttpRequest&) {
                                    HttpResponse response;
                                    response.body = body;
                                    return response;
                                })
                        .has_value());
        // What the peer was told this client accepts, answered verbatim: the only way to see
        // the advertisement from the client's own side of the wire.
        ASSERT_TRUE(server_
                        ->route(HttpMethod::GET, "/echo-accept",
                                [](const HttpRequest& request) {
                                    HttpResponse response;
                                    const std::string* accept = request.header("accept-encoding");
                                    response.body = accept == nullptr ? "none" : *accept;
                                    return response;
                                })
                        .has_value());
        // A coding this client was never given a decoder for.
        ASSERT_TRUE(server_
                        ->route(HttpMethod::GET, "/unknown-coding",
                                [](const HttpRequest&) {
                                    HttpResponse response;
                                    response.body = "packed by something else";
                                    response.headers.emplace_back("Content-Encoding", "br");
                                    return response;
                                })
                        .has_value());
        // The right label on the wrong bytes: a peer that claims gzip and sends prose.
        ASSERT_TRUE(server_
                        ->route(HttpMethod::GET, "/lying-gzip",
                                [](const HttpRequest&) {
                                    HttpResponse response;
                                    response.body = "this is not a deflate stream";
                                    response.headers.emplace_back("Content-Encoding", "gzip");
                                    return response;
                                })
                        .has_value());
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        if (server_ != nullptr) {
            server_->stop();
        }
    }

    // A client that can read gzip -- and, because the two are one field, one that advertises
    // it too.
    std::unique_ptr<HttpClient> GzipClient() {
        HttpClientOptions options;
        options.content_coding.decoders.emplace_back("gzip", compressor_);
        return std::make_unique<HttpClient>("127.0.0.1", server_->port(), options);
    }

    // A client with no opinion about codings: the default, and byte for byte the client that
    // existed before this field did.
    std::unique_ptr<HttpClient> PlainClient() {
        return std::make_unique<HttpClient>("127.0.0.1", server_->port(), HttpClientOptions{});
    }

    DefaultReactor reactor_;
    std::shared_ptr<const Compressor> compressor_;
    std::unique_ptr<HttpServer> server_;
    std::thread loop_;
};

// The advertisement is derived from the decoders, so a client that can read gzip says so
// without being told twice.
TEST_F(HttpClientContentCodingTest, AdvertisesTheCodingItCanDecode) {
    auto client = GzipClient();
    const auto response = client->get("/echo-accept");
    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->body, "gzip");
}

// No decoder, no advertisement: a client that cannot read a coding must not ask for it, or the
// peer would answer in a language this endpoint cannot speak.
TEST_F(HttpClientContentCodingTest, AdvertisesNothingWithoutADecoder) {
    auto client = PlainClient();
    const auto response = client->get("/echo-accept");
    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->body, "none");
}

// The round trip: the answer arrives compressed and is handed back as the bytes the handler
// wrote. The `Content-Encoding` field describes what was on the wire, so it goes with the
// coding -- a caller that got a decoded body must not be told it is still encoded. The length
// goes with it for the same reason: it counted the compressed bytes.
TEST_F(HttpClientContentCodingTest, DecodesWhatItAdvertised) {
    auto client = GzipClient();
    const auto response = client->get("/packed");
    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());

    EXPECT_EQ(response->body, compressible_body(8192));
    EXPECT_EQ(response->header("content-encoding"), nullptr);
    EXPECT_EQ(response->header("content-length"), nullptr);
    const std::string* vary = response->header("vary");
    ASSERT_NE(vary, nullptr);
    EXPECT_NE(vary->find("Accept-Encoding"), std::string::npos) << *vary;
}

// A coding that was never advertised is refused, and the refusal is its own error: the peer's
// bytes are well formed, they are simply in a language this client was not given.
TEST_F(HttpClientContentCodingTest, RefusesACodingItNeverAdvertised) {
    auto client = GzipClient();
    const auto response = client->get("/unknown-coding");
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::HTTP_UNSUPPORTED_CONTENT_CODING);
}

// The right label on the wrong bytes: decoding fails, and it fails as a decode error rather
// than as a body the caller would have taken for text.
TEST_F(HttpClientContentCodingTest, RefusesAMalformedCompressedBody) {
    auto client = GzipClient();
    const auto response = client->get("/lying-gzip");
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::MALFORMED_FRAME);
}

// A plain answer to a client that advertised a coding is not an error and not a decode: the
// peer chose identity, and its bytes pass through untouched.
TEST_F(HttpClientContentCodingTest, TakesAPlainBodyThroughUnchanged) {
    auto client = GzipClient();
    const auto response = client->get("/plain-big");
    ASSERT_TRUE(response.has_value()) << tinyrpc::to_string(response.error());
    EXPECT_EQ(response->body, compressible_body(8192));
    EXPECT_EQ(response->header("content-encoding"), nullptr);
}
}  // namespace
