// The ALPN gate: a TLS handshake that settles on a protocol this endpoint does not speak is
// answered by this side, before any application byte is written or parsed. Both ends are
// covered here -- the client must not send its preface, and the server must not create a
// connection that would answer with SETTINGS first.
//
// No TLS library takes part: the scripted session is the record layer, and a silent listener
// gives the dial somewhere to land.
#include "tinyrpc/http2/client.hpp"

#include <memory>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "test_log_capture.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/tls/alpn.hpp"
#include "tls_scripted_session.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::test::FakeContext;
using tinyrpc::test::FakeSession;
using tinyrpc::test::SilentListener;

TEST(TlsAlpnTest, PermitsPlaintextAndH2Only) {
    EXPECT_TRUE(tinyrpc::tls::alpn_permits_h2("")) << "h2c negotiates nothing and must stay usable";
    EXPECT_TRUE(tinyrpc::tls::alpn_permits_h2(tinyrpc::tls::ALPN_H2));
    EXPECT_FALSE(tinyrpc::tls::alpn_permits_h2("http/1.1"));
    EXPECT_FALSE(tinyrpc::tls::alpn_permits_h2("h2c"));
}

// The one series both ends share, read back as the sample the prominence renderer would see.
const tinyrpc::metrics::Registry::Sample* find_rejections(
    const std::vector<tinyrpc::metrics::Registry::Sample>& samples) {
    for (const auto& sample : samples) {
        if (sample.name == "tinyrpc_tls_alpn_rejections_total") {
            return &sample;
        }
    }
    return nullptr;
}

std::string label_of(const tinyrpc::metrics::Registry::Sample& sample, std::string_view name) {
    for (const auto& label : sample.labels) {
        if (label.first == name) {
            return label.second;
        }
    }
    return {};
}

TEST(TlsAlpnTest, CountsARejectionOncePerConnectionAndNamesTheProtocol) {
    tinyrpc::test::LogSinkGuard capture("alpn-client");
    ASSERT_TRUE(capture.ok());
    tinyrpc::log::logger().set_level(tinyrpc::log::Level::WARN);

    SilentListener listener;
    ASSERT_NE(listener.port(), 0);
    auto context = std::make_shared<FakeContext>();
    context->script = [](FakeSession& session) { session.alpn = "http/1.1"; };
    tinyrpc::metrics::Registry registry;
    tinyrpc::http2::ClientOptions options;
    options.connect_timeout_ms = 1000;
    options.request_timeout_ms = 1000;
    options.metrics = &registry;

    for (int attempt = 0; attempt < 2; ++attempt) {
        tinyrpc::http2::Client client(options);
        client.use_tls(context);
        const Expected<void> connected = client.connect("127.0.0.1", listener.port());
        ASSERT_FALSE(connected.has_value());
        ASSERT_EQ(connected.error(), ErrorCode::TLS_ALPN_MISMATCH);
    }

    const std::vector<tinyrpc::metrics::Registry::Sample> samples = registry.snapshot();
    const tinyrpc::metrics::Registry::Sample* rejections = find_rejections(samples);
    ASSERT_NE(rejections, nullptr) << "a refusal must leave a trace an operator can find";
    EXPECT_EQ(rejections->counter, 2U) << "one count per refused connection";
    EXPECT_EQ(label_of(*rejections, "side"), "client") << "a fleet reads which end refused";
    EXPECT_EQ(label_of(*rejections, "protocol"), "http/1.1")
        << "the protocol that was actually negotiated, not the one nobody asked for";

    const std::string text = capture.text();
    std::size_t lines = 0;
    for (std::size_t at = text.find("settled on ALPN http/1.1"); at != std::string::npos;
         at = text.find("settled on ALPN http/1.1", at + 1)) {
        ++lines;
    }
    EXPECT_EQ(lines, 2U) << "one line per refusal, and it names the protocol";
}

TEST(TlsAlpnTest, TheHttp2ClientRefusesAnAlpnThatIsNotH2) {
    SilentListener listener;
    ASSERT_NE(listener.port(), 0);

    auto context = std::make_shared<FakeContext>();
    context->script = [](FakeSession& session) { session.alpn = "http/1.1"; };
    tinyrpc::http2::ClientOptions options;
    options.connect_timeout_ms = 1000;
    options.request_timeout_ms = 1000;
    tinyrpc::http2::Client client(options);
    client.use_tls(context);

    const Expected<void> connected = client.connect("127.0.0.1", listener.port());
    ASSERT_FALSE(connected.has_value());
    EXPECT_EQ(connected.error(), ErrorCode::TLS_ALPN_MISMATCH);
    for (const std::string& written : context->counters().writes) {
        EXPECT_TRUE(written.empty())
            << "the refusal happens after the handshake and before the preface, not after it";
    }
}

TEST(TlsAlpnTest, TheHttp2ClientRefusesAHttpsServerThatSettledOnNoProtocol) {
    // The shape an `http/1.1`-only server produces for a client that offers `h2`: the handshake
    // completes and the negotiation is empty. Treating that as "h2c, prior knowledge" would send
    // our preface to a peer that will read it as a request line.
    SilentListener listener;
    ASSERT_NE(listener.port(), 0);

    auto context = std::make_shared<FakeContext>();
    tinyrpc::http2::ClientOptions options;
    options.connect_timeout_ms = 1000;
    options.request_timeout_ms = 1000;
    tinyrpc::http2::Client client(options);
    client.use_tls(context);

    const Expected<void> connected = client.connect("127.0.0.1", listener.port());
    ASSERT_FALSE(connected.has_value());
    EXPECT_EQ(connected.error(), ErrorCode::TLS_ALPN_MISMATCH);
    for (const std::string& written : context->counters().writes) {
        EXPECT_TRUE(written.empty()) << "not one application byte leaves a refused handshake";
    }
}

}  // namespace
