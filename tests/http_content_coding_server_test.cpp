// A response marked compressible is only worth the marking if the bytes on the wire actually
// change, and the decision has three inputs a unit test on the negotiation alone cannot reach:
// what the caller advertised, what the listener was configured with, and whether the handler
// opted in at all. These cases drive a real listener over a raw socket, because the assertion
// that matters is made on the head and the body as the peer receives them -- `Content-Encoding`,
// `Vary`, `Content-Length` and a body that decompresses back to what the handler wrote.
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"

#include "test_socket_compat.hpp"

#include <cctype>
#include <cerrno>  // IWYU pragma: keep
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <gtest/gtest.h>

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/compress/registry.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace {

namespace codes = tinyrpc::http::codes;

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::FdGuard;
using tinyrpc::http::HttpMethod;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::HttpServer;

// One socket carrying whatever the test wants to say. Every request here asks for
// `Connection: close`, so a read that runs to the end of the stream is a read of exactly one
// answer -- no framing to reassemble, and no length to agree on before reading.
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

// A head and a body split at the blank line: the fields of interest are in the head, and the
// body is everything after it because the connection closes where the answer ends.
struct RawResponse {
    std::string head;
    std::string body;

    bool has_field(std::string_view name) const { return count(name) != 0; }

    // Empty when the field is absent. Values here never are, so "empty means absent" costs
    // nothing and keeps the assertions readable.
    std::string field(std::string_view name) const {
        std::size_t cursor = 0;
        while (cursor < head.size()) {
            const std::size_t end = head.find("\r\n", cursor);
            const std::string_view line{head.data() + cursor,
                                        (end == std::string::npos ? head.size() : end) - cursor};
            const std::size_t colon = line.find(':');
            if (colon != std::string_view::npos && same_name(line.substr(0, colon), name)) {
                std::string value{line.substr(colon + 1)};
                while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
                    value.erase(value.begin());
                }
                return value;
            }
            if (end == std::string::npos) {
                break;
            }
            cursor = end + 2;
        }
        return {};
    }

    // How many times a field appears. A duplicated `Content-Encoding` is not visible in
    // `field()`, which returns the first one, and a peer would read two fields as two layers.
    std::size_t count(std::string_view name) const {
        std::size_t found = 0;
        std::size_t cursor = 0;
        while (cursor < head.size()) {
            const std::size_t end = head.find("\r\n", cursor);
            const std::string_view line{head.data() + cursor,
                                        (end == std::string::npos ? head.size() : end) - cursor};
            const std::size_t colon = line.find(':');
            if (colon != std::string_view::npos && same_name(line.substr(0, colon), name)) {
                ++found;
            }
            if (end == std::string::npos) {
                break;
            }
            cursor = end + 2;
        }
        return found;
    }

    static bool same_name(std::string_view left, std::string_view right) {
        if (left.size() != right.size()) {
            return false;
        }
        for (std::size_t index = 0; index < left.size(); ++index) {
            if (std::tolower(static_cast<unsigned char>(left[index])) !=
                std::tolower(static_cast<unsigned char>(right[index]))) {
                return false;
            }
        }
        return true;
    }
};

RawResponse split(const std::string& raw) {
    RawResponse response;
    const std::size_t blank = raw.find("\r\n\r\n");
    if (blank == std::string::npos) {
        response.head = raw;
        return response;
    }
    response.head = raw.substr(0, blank + 2);
    response.body = raw.substr(blank + 4);
    return response;
}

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

// Every case shares one listener shape: four routes that differ only in what the handler
// says about its own body, so an assertion about a coding is never an assertion about a
// route table.
class HttpContentCodingServerTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        compressor_ = tinyrpc::compress::make_compressor("gzip", 1);
        ASSERT_NE(compressor_, nullptr);
    }

    void StartServer(HttpServer::Options options) {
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
        ASSERT_TRUE(server_
                        ->route(HttpMethod::GET, "/plain",
                                [body](const HttpRequest&) {
                                    HttpResponse response;
                                    response.body = body;
                                    return response;
                                })
                        .has_value());
        ASSERT_TRUE(server_
                        ->route(HttpMethod::GET, "/small",
                                [](const HttpRequest&) {
                                    HttpResponse response;
                                    response.body = compressible_body(64);
                                    response.compressible = true;
                                    return response;
                                })
                        .has_value());
        ASSERT_TRUE(server_
                        ->route(HttpMethod::GET, "/vary",
                                [body](const HttpRequest&) {
                                    HttpResponse response;
                                    response.body = body;
                                    response.compressible = true;
                                    response.headers.emplace_back("Vary", "Origin");
                                    return response;
                                })
                        .has_value());
        // A handler that packed its own bytes and said so, with the length it chose. Both
        // fields belong to the handler; the listener's coding must not touch either.
        ASSERT_TRUE(server_
                        ->route(HttpMethod::GET, "/self-coded",
                                [body](const HttpRequest&) {
                                    HttpResponse response;
                                    response.body = body;
                                    response.compressible = true;
                                    response.headers.emplace_back("Content-Encoding", "br");
                                    response.headers.emplace_back("Content-Length",
                                                                  std::to_string(body.size()));
                                    return response;
                                })
                        .has_value());
        const std::string megabyte = compressible_body(1U << 20);
        ASSERT_TRUE(server_
                        ->route(HttpMethod::GET, "/megabyte",
                                [megabyte](const HttpRequest&) {
                                    HttpResponse response;
                                    response.body = megabyte;
                                    response.compressible = true;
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

    HttpServer::Options GzipOptions() {
        HttpServer::Options options;
        options.content_coding.encoding = "gzip";
        options.content_coding.compressor = compressor_;
        return options;
    }

    // One request, one answer, on a fresh connection.
    RawResponse Ask(std::string_view target, std::string_view extra_fields = {}) {
        RawConnection connection(server_->port());
        EXPECT_TRUE(connection.ok());
        std::string request = "GET ";
        request.append(target);
        request.append(" HTTP/1.1\r\nHost: test\r\nConnection: close\r\n");
        request.append(extra_fields);
        request.append("\r\n");
        EXPECT_TRUE(connection.send(request));
        return split(connection.read_to_close());
    }

    std::string gunzip(std::string_view packed) {
        Buffer decoded;
        EXPECT_TRUE(compressor_->decompress(BufferView(packed), 4U << 20, decoded).has_value());
        return std::string(reinterpret_cast<const char*>(decoded.data()), decoded.size());
    }

    DefaultReactor reactor_;
    std::shared_ptr<const tinyrpc::codec::Compressor> compressor_;
    std::unique_ptr<HttpServer> server_;
    std::thread loop_;
};

// The whole point of the option: a caller that named the coding gets the coding, and the
// three fields that make the answer usable all show up together.
TEST_F(HttpContentCodingServerTest, EncodesABodyTheCallerAdvertised) {
    StartServer(GzipOptions());
    const RawResponse response = Ask("/packed", "Accept-Encoding: gzip\r\n");

    ASSERT_EQ(response.field("content-encoding"), "gzip");
    EXPECT_EQ(response.field("vary"), "Accept-Encoding");
    const std::string original = compressible_body(8192);
    EXPECT_LT(response.body.size(), original.size());
    EXPECT_EQ(response.body.size(),
              static_cast<std::size_t>(std::stoul(response.field("content-length"))));
    EXPECT_EQ(gunzip(response.body), original);
}

// No advertisement is a preference for identity, not a request for the default: nothing about
// the answer may change, which is what keeps an old client's cached bytes identical.
TEST_F(HttpContentCodingServerTest, SendsPlainWhenTheCallerDidNotAdvertise) {
    StartServer(GzipOptions());
    const RawResponse response = Ask("/packed");

    EXPECT_FALSE(response.has_field("content-encoding"));
    EXPECT_FALSE(response.has_field("vary"));
    EXPECT_EQ(response.body, compressible_body(8192));
}

// Opting in is the handler's call. A body the handler said nothing about travels as written
// even when the caller asked for a coding, because the handler is the one that knows whether
// the bytes are already packed.
TEST_F(HttpContentCodingServerTest, SendsPlainWhenTheHandlerDidNotOptIn) {
    StartServer(GzipOptions());
    const RawResponse response = Ask("/plain", "Accept-Encoding: gzip\r\n");

    EXPECT_FALSE(response.has_field("content-encoding"));
    EXPECT_EQ(response.body, compressible_body(8192));
}

// Below the floor the framing costs more than it saves, so the answer stays plain and, more
// importantly, keeps its `Vary` -- a cache still has to know the answer depended on the
// request's coding even when this particular answer chose not to encode.
TEST_F(HttpContentCodingServerTest, KeepsASmallBodyPlain) {
    StartServer(GzipOptions());
    const RawResponse response = Ask("/small", "Accept-Encoding: gzip\r\n");

    EXPECT_FALSE(response.has_field("content-encoding"));
    EXPECT_EQ(response.body, compressible_body(64));
}

// The one case where the answer cannot satisfy the request: identity is refused and the only
// coding this endpoint produces is not on offer. A 406 is the actionable answer -- a client
// that can retry with a coding it accepts knows exactly what to change.
TEST_F(HttpContentCodingServerTest, RefusesWith406WhenNothingItCanProduceIsAccepted) {
    StartServer(GzipOptions());
    const RawResponse response = Ask("/packed", "Accept-Encoding: identity;q=0\r\n");

    EXPECT_NE(response.head.find("406"), std::string::npos) << response.head;
    EXPECT_FALSE(response.has_field("content-encoding"));
}

// A handler's own `Vary` is a statement about its answer and must survive this layer's
// addition: replacing it would make a shared cache serve one origin's answer to another.
TEST_F(HttpContentCodingServerTest, AppendsToAVaryTheHandlerAlreadyWrote) {
    StartServer(GzipOptions());
    const RawResponse response = Ask("/vary", "Accept-Encoding: gzip\r\n");

    ASSERT_EQ(response.field("content-encoding"), "gzip");
    EXPECT_EQ(response.field("vary"), "Origin, Accept-Encoding");
}

// Without the option nothing changes for anyone: this is the behaviour every deployment had
// before the field existed, and it is the default a listener starts from.
TEST_F(HttpContentCodingServerTest, LeavesEveryResponsePlainWhenNoCodingIsConfigured) {
    StartServer(HttpServer::Options{});
    const RawResponse response = Ask("/packed", "Accept-Encoding: gzip\r\n");

    EXPECT_FALSE(response.has_field("content-encoding"));
    EXPECT_EQ(response.body, compressible_body(8192));
}

// A megabyte is the size where a coding stops being a header and becomes a buffer: the answer
// has to arrive whole, decompress to the exact bytes the handler wrote, and fit the length the
// head declared.
TEST_F(HttpContentCodingServerTest, RoundTripsAMegabyteUnderGzip) {
    StartServer(GzipOptions());
    const std::string original = compressible_body(1U << 20);
    const RawResponse response = Ask("/megabyte", "Accept-Encoding: gzip\r\n");

    ASSERT_EQ(response.field("content-encoding"), "gzip");
    EXPECT_LT(response.body.size(), original.size() / 4);
    EXPECT_EQ(gunzip(response.body), original);
}
// A handler that named a coding owns the framed answer. Encoding on top would put a second
// `Content-Encoding` on the head -- a peer reads two fields as two layers and undoes both --
// and would leave a length describing the bytes before the second layer existed. The opt-in
// is honoured by leaving the answer exactly as the handler wrote it.
TEST_F(HttpContentCodingServerTest, LeavesAnAnswerThatAlreadyNamesItsOwnCodingAlone) {
    StartServer(GzipOptions());
    const RawResponse response = Ask("/self-coded", "Accept-Encoding: gzip\r\n");
    const std::string original = compressible_body(8192);

    EXPECT_EQ(response.count("content-encoding"), 1U);
    EXPECT_EQ(response.field("content-encoding"), "br");
    EXPECT_EQ(response.field("content-length"), std::to_string(original.size()));
    EXPECT_EQ(response.body, original);
}
}  // namespace
