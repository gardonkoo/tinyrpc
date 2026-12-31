// What a second connection to the same peer gets for free: the session the first one produced.
//
// Two questions live here, and they are one question. Does the registry say a backend can resume
// (and does it keep saying no where nothing implements it)? And when a dial carries material
// forward, does a second dial to the same peer actually shorten the handshake?
//
// The first connection makes two calls on purpose. TLS 1.3 hands the ticket over after the
// handshake finishes, so a connection that closes on the same read that delivered the reply has
// nothing to keep yet -- the second call is what makes the engine process that flight, and it is
// also what any client that stays connected does.

#include <gtest/gtest.h>

#include "tls_fixture.hpp"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/tls/assembly.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/net/tls/registry.hpp"
#include "tinyrpc/net/tls/resolve.hpp"
#include "tinyrpc/net/tls/session_store.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::Expected;
using tinyrpc::rpc::RpcChannel;
using tinyrpc::rpc::RpcServer;
using tinyrpc::tls::Assembly;
using tinyrpc::tls::Capabilities;
using tinyrpc::tls::make_assembly;
using tinyrpc::tls::Options;
using tinyrpc::tls::PeerKey;
using tinyrpc::tls::SessionStore;

Expected<Buffer> echo(std::string_view /*method*/, BufferView request) {
    std::string reply = "secured:";
    reply.append(reinterpret_cast<const char*>(request.data()), request.size());
    Buffer out;
    out.append(reply.data(), reply.size());
    return out;
}

Assembly server_assembly(const tinyrpc::test::CertificateFiles& files, std::string_view provider) {
    const auto assembly = make_assembly(tinyrpc::test::server_settings(provider, files));
    return assembly.has_value() ? assembly.value() : Assembly{};
}

Assembly client_assembly(const tinyrpc::test::CertificateFiles& files, std::string_view provider) {
    const auto assembly = make_assembly(tinyrpc::test::client_settings(provider, files));
    return assembly.has_value() ? assembly.value() : Assembly{};
}

void call_echo(RpcChannel& channel) {
    const auto answer = channel.call("Echo", "Call", BufferView(std::string_view("ping")), 5000);
    if (!answer.has_value()) {
        ADD_FAILURE() << "call over TLS failed with " << tinyrpc::to_string(answer.error());
        return;
    }
    const std::string got(reinterpret_cast<const char*>(answer->view().data()),
                          answer->view().size());
    EXPECT_EQ(got, "secured:ping");
}

// The capability, per backend, pinned by name: both backends implement the whole path, so both
// say yes. Either change alters what the registry promises a deployment, and neither should pass
// without editing this test.
TEST(TlsResumptionTest, TheCapabilityIsPinnedPerBackend) {
    for (std::string_view name : tinyrpc::tls::available_providers()) {
        SCOPED_TRACE(std::string(name));
        const Capabilities* capabilities = tinyrpc::tls::find_capabilities(name);
        ASSERT_NE(capabilities, nullptr);
        if (name == "openssl" || name == "mbedtls") {
            EXPECT_TRUE(capabilities->session_reuse);
            // Whether a deployment key can be installed is pinned where it is proven rather than
            // here: `tls_ticket_key_test.cpp` makes a server accept a ticket key and only runs on
            // a provider that claims this, and the backend that denies it refuses the key. The
            // bit is therefore consistent with the behaviour in both directions without this test
            // having to know which OpenSSL the build found.
        }
    }
}

// The key a dial files its material under covers everything the server is chosen by: the address
// reached, the name sent in SNI, and the protocols offered. A store keyed on the whole tuple
// cannot hand material to a peer that is not the one it came from, which is what turns a key
// difference into a full handshake rather than a failed one.
TEST(TlsResumptionTest, TheKeyCoversTheWholePeerIdentity) {
    Options options;
    options.server_name = "localhost";
    options.alpn = {"tinyrpc"};

    const PeerKey base =
        tinyrpc::tls::peer_key(tinyrpc::tls::Endpoint::connect("127.0.0.1"), options);
    const PeerKey same =
        tinyrpc::tls::peer_key(tinyrpc::tls::Endpoint::connect("127.0.0.1"), options);
    EXPECT_EQ(base, same) << "the same dial has to file and find under one key";

    Options other_address;
    other_address.server_name = "localhost";
    other_address.alpn = options.alpn;
    EXPECT_NE(base,
              tinyrpc::tls::peer_key(tinyrpc::tls::Endpoint::connect("10.1.2.3"), other_address));

    Options other_name;
    other_name.server_name = "other.example";
    other_name.alpn = options.alpn;
    EXPECT_NE(base,
              tinyrpc::tls::peer_key(tinyrpc::tls::Endpoint::connect("127.0.0.1"), other_name));

    Options other_alpn;
    other_alpn.server_name = options.server_name;
    other_alpn.alpn = {"tinyrpc", "h2"};
    EXPECT_NE(base,
              tinyrpc::tls::peer_key(tinyrpc::tls::Endpoint::connect("127.0.0.1"), other_alpn));

    const PeerKey other_port =
        tinyrpc::tls::peer_key(tinyrpc::tls::Endpoint::connect("127.0.0.1", 8443), options);
    EXPECT_NE(base, other_port) << "the same address on another port is another server";
    EXPECT_EQ(other_port,
              tinyrpc::tls::peer_key(tinyrpc::tls::Endpoint::connect("127.0.0.1", 8443), options));

    // The tuple decides where the material goes; the store then keeps the halves apart.
    SessionStore store;
    PeerKey elsewhere = base;
    elsewhere.host = "10.1.2.3";
    store.put(base, std::string("material"));
    EXPECT_TRUE(store.take(elsewhere).empty()) << "another peer must not receive this material";
    EXPECT_EQ(store.take(base), "material");
}

TEST(TlsResumptionTest, TheSecondConnectionToTheSamePeerResumes) {
    bool carried_any = false;
    for (std::string_view provider : tinyrpc::tls::available_providers()) {
        const Capabilities* capabilities = tinyrpc::tls::find_capabilities(provider);
        if (capabilities == nullptr || !capabilities->session_reuse) {
            continue;
        }
        carried_any = true;
        SCOPED_TRACE(std::string(provider));
        tinyrpc::test::CertificateFiles files;
        ASSERT_TRUE(files.ok());

        RpcServer::Options options;
        options.tls = server_assembly(files, provider);
        ASSERT_TRUE(options.tls.enabled()) << "the [tls] section did not resolve";

        RpcServer server(1, options);
        ASSERT_TRUE(server.register_service("Echo", echo).has_value());
        ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
        server.start_background();

        // One assembly, so one store: two channels handed the same handle share what the first
        // learns, which is the shape a process that opens a channel per worker actually has.
        const Assembly shared = client_assembly(files, provider);
        ASSERT_TRUE(shared.enabled());
        ASSERT_NE(shared.client_store(), nullptr);

        RpcChannel first("127.0.0.1", server.port());
        first.set_tls(shared);
        call_echo(first);
        call_echo(first);
        first.close();

        RpcChannel second("127.0.0.1", server.port());
        second.set_tls(shared);
        call_echo(second);
        second.close();

        const SessionStore::Counters counters = shared.client_store()->counters();
        EXPECT_EQ(counters.full, 1U) << "the first dial cannot resume anything";
        EXPECT_EQ(counters.resumed, 1U) << "the second dial to the same peer has to resume";
        EXPECT_EQ(shared.client_store()->size(), 1U) << "one peer, one session";

        server.stop();
    }
    if (!carried_any) {
        GTEST_SKIP() << "this build carries no provider that can resume a session";
    }
}

}  // namespace
