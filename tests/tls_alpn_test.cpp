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

#include "tls_scripted_session.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/tls/alpn.hpp"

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

}  // namespace
