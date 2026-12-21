// What a TLS transport's own answer does to the two HTTP clients. A record layer that has no
// plaintext yet refuses the read with a state only it knows about -- the call never reached
// the socket -- so a client that reads the platform error instead turns "try later" into a
// broken connection. These cases pin both halves: the wait is retryable, and a genuinely
// broken record layer still fails without waiting.
//
// No TLS library takes part: the scripted session stands in for the backend, which is the
// only way this runs in a build that links no provider at all.
#include "tinyrpc/http/http_client.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <memory>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/client.hpp"
#include "tls_scripted_session.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::http::HttpClient;
using tinyrpc::http::HttpClientOptions;
using tinyrpc::http::HttpResponseMessage;
using tinyrpc::INVALID_NATIVE_SOCKET;
using tinyrpc::test::FakeContext;
using tinyrpc::test::FakeSession;
using tinyrpc::test::FlushStep;

FdGuard make_silent_listener() {
    Expected<FdGuard> created = tinyrpc::create_tcp_listener("127.0.0.1", 0);
    if (!created.has_value()) {
        return FdGuard(INVALID_NATIVE_SOCKET);
    }
    return std::move(created.value());
}

// A listener nothing accepts from: the dial completes through the backlog and every byte above
// the socket is answered by the scripted record layer, so no peer is needed.
class SilentListener {
public:
    SilentListener() : fd_(make_silent_listener()) {
        if (!tinyrpc::is_valid_native_socket(fd_.get())) {
            return;
        }
        const Expected<std::uint16_t> bound = tinyrpc::bound_port(fd_.get());
        if (bound.has_value()) {
            port_ = bound.value();
        }
    }

    std::uint16_t port() const noexcept { return port_; }

private:
    FdGuard fd_;
    std::uint16_t port_ = 0;
};

TEST(HttpTlsStatusTest, ATryLaterReadTimesOutInsteadOfFailing) {
    SilentListener listener;
    ASSERT_NE(listener.port(), 0);

    auto context = std::make_shared<FakeContext>();
    context->script = [](FakeSession& session) {
        // EAGAIN is the record layer's "no plaintext yet".
        session.read_result = -1;
        session.read_error = EAGAIN;
    };
    HttpClientOptions options;
    options.connect_timeout_ms = 1000;
    options.read_timeout_ms = 40;
    HttpClient client("127.0.0.1", listener.port(), options, context);

    const Expected<HttpResponseMessage> response = client.get("/");
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::CONNECTION_TIMEOUT)
        << "a wait the transport asked for must not be classified as a broken connection";
}

TEST(HttpTlsStatusTest, ABrokenRecordLayerFailsWithoutWaiting) {
    SilentListener listener;
    ASSERT_NE(listener.port(), 0);

    auto context = std::make_shared<FakeContext>();
    context->script = [](FakeSession& session) {
        session.owed = 1;
        session.flush_script.assign(1, FlushStep{-1, EPIPE, 0});
    };
    HttpClientOptions options;
    options.connect_timeout_ms = 1000;
    options.read_timeout_ms = 40;
    HttpClient client("127.0.0.1", listener.port(), options, context);

    const Expected<HttpResponseMessage> response = client.get("/");
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::IO_ERROR);
}

TEST(HttpTlsStatusTest, TheHttp2ClientRetriesATryLaterRead) {
    SilentListener listener;
    ASSERT_NE(listener.port(), 0);

    auto context = std::make_shared<FakeContext>();
    context->script = [](FakeSession& session) {
        session.read_result = -1;
        session.read_error = EAGAIN;
    };
    tinyrpc::http2::ClientOptions options;
    options.connect_timeout_ms = 1000;
    options.request_timeout_ms = 40;
    tinyrpc::http2::Client client(options);
    client.use_tls(context);

    const Expected<void> connected = client.connect("127.0.0.1", listener.port());
    ASSERT_FALSE(connected.has_value());
    EXPECT_EQ(connected.error(), ErrorCode::CONNECTION_TIMEOUT);
}

TEST(HttpTlsStatusTest, TheHttp2ClientReportsAPeerClosedStream) {
    SilentListener listener;
    ASSERT_NE(listener.port(), 0);

    auto context = std::make_shared<FakeContext>();
    context->script = [](FakeSession& session) { session.read_result = 0; };
    tinyrpc::http2::ClientOptions options;
    options.connect_timeout_ms = 1000;
    options.request_timeout_ms = 40;
    tinyrpc::http2::Client client(options);
    client.use_tls(context);

    const Expected<void> connected = client.connect("127.0.0.1", listener.port());
    ASSERT_FALSE(connected.has_value());
    EXPECT_EQ(connected.error(), ErrorCode::CONNECTION_CLOSED);
}

}  // namespace
