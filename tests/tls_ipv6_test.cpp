// TLS on the v6 loopback, and where an IP literal lands on the rule #150 landed.
//
// Two facts are pinned here. The first is that a TLS listener bound to `::1` carries h2 all
// the way to a unary reply -- ALPN settled on `h2`, a preface exchanged and a gRPC message
// answered over the record layer -- because the family work under it could otherwise be
// correct and still be unusable by the one client that encrypts.
//
// The second is the identity rule. #150 says a verifying client compares `server_name`
// against the certificate: DNS names against dNSName entries, IP literals against iPAddress
// entries. What that means in practice depends on the provider, and a test that pretended
// otherwise would be asserting a capability rather than the tree:
//
//   * OpenSSL 3 recognises an IP literal in `SSL_set1_host` and compares it against the
//     iPAddress SANs, so `::1` matches a certificate carrying IP:::1 and `::2` does not.
//   * mbedTLS 3.5 compares the hostname only against dNSName entries, so an address never
//     matches and a verifying client refuses every TLS endpoint it reaches by address. That
//     is fail-closed rather than a hole: the refusal is what a client that cannot check the
//     name is supposed to do, and `verify_hostname = false` is the documented way past it.
//
// The cases below separate the two: what every provider must agree on is asserted for every
// provider, and what only OpenSSL can do today is asserted where the provider is named.
#include "test_socket_compat.hpp"
#include "tls_fixture.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "gtest/gtest.h"
#include "reactor_loop.hpp"

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/client.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/tls/alpn.hpp"
#include "tinyrpc/net/tls/assembly.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/net/tls/registry.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/net/tls/tls_options.hpp"
#include "tinyrpc/util/buffer.hpp"

namespace tinyrpc {
class BufferView;
}  // namespace tinyrpc

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::Expected;
using tinyrpc::http2::Client;
using tinyrpc::http2::GrpcReply;
using tinyrpc::http2::GrpcRequest;
using tinyrpc::http2::GrpcStatus;
using tinyrpc::http2::Http2Server;

tinyrpc::tls::TlsSettings server_settings(std::string_view provider, const std::string& chain,
                                          const std::string& key) {
    tinyrpc::tls::TlsSettings settings;
    settings.enabled = true;
    settings.provider = std::string(provider);
    settings.options.role = tinyrpc::tls::Role::Server;
    settings.options.certificate_chain = chain;
    settings.options.private_key = key;
    settings.options.verify_peer = false;
    // The one protocol this endpoint speaks, so the negotiation has something to settle on:
    // over TLS the h2 client refuses a handshake that agreed on nothing (RFC 9113 3.2).
    settings.options.alpn = {std::string(tinyrpc::tls::ALPN_H2)};
    return settings;
}

// `server_name` is the name the certificate is compared with, deliberately separate from the
// address the socket dials: a deployment reaching a v6 endpoint by address still names the
// host it means, and the two are allowed to differ.
tinyrpc::tls::TlsSettings client_settings(std::string_view provider, const std::string& anchors,
                                          std::string_view server_name, bool verify_hostname) {
    tinyrpc::tls::TlsSettings settings;
    settings.enabled = true;
    settings.provider = std::string(provider);
    settings.options.role = tinyrpc::tls::Role::Client;
    settings.options.trusted_ca = anchors;
    settings.options.verify_peer = true;
    settings.options.verify_hostname = verify_hostname;
    settings.options.server_name = std::string(server_name);
    settings.options.alpn = {std::string(tinyrpc::tls::ALPN_H2)};
    return settings;
}

// An h2 endpoint on `::1` behind TLS, plus the loop that serves it.
class Endpoint {
public:
    explicit Endpoint(const tinyrpc::tls::TlsSettings& settings) {
        if (settings.options.alpn.empty()) {
            error_ = tinyrpc::ErrorCode::INVALID_ARGUMENT;
            return;
        }
        if (!reactor_.open().has_value()) {
            error_ = tinyrpc::ErrorCode::IO_ERROR;
            return;
        }
        const Expected<tinyrpc::tls::Assembly> assembly = tinyrpc::tls::make_assembly(settings);
        if (!assembly.has_value()) {
            error_ = assembly.error();
            return;
        }
        Http2Server::Options options;
        options.tls = assembly.value();
        server_ = std::make_unique<Http2Server>(reactor_, options);
        server_->route("/echo/Echo", [](const GrpcRequest& request) {
            GrpcReply reply;
            reply.message = "echo:" + request.message;
            return reply;
        });
        if (!server_->start("::1", 0).has_value()) {
            error_ = tinyrpc::ErrorCode::SOCKET_IO_ERROR;
            return;
        }
        loop_ = std::make_unique<tinyrpc::test::ReactorLoop>(reactor_);
    }

    ~Endpoint() {
        loop_.reset();
        if (server_ != nullptr) {
            server_->stop();
        }
    }

    Endpoint(const Endpoint&) = delete;
    Endpoint& operator=(const Endpoint&) = delete;

    [[nodiscard]] bool ok() const noexcept {
        return server_ != nullptr && error_ == tinyrpc::ErrorCode::OK;
    }
    [[nodiscard]] tinyrpc::ErrorCode error() const noexcept { return error_; }
    [[nodiscard]] std::uint16_t port() const noexcept { return server_->port(); }

private:
    DefaultReactor reactor_;
    std::unique_ptr<Http2Server> server_;
    std::unique_ptr<tinyrpc::test::ReactorLoop> loop_;
    tinyrpc::ErrorCode error_ = tinyrpc::ErrorCode::OK;
};

Buffer text(std::string_view value) {
    Buffer buffer;
    buffer.append(value);
    return buffer;
}

}  // namespace

// The whole h2 path over TLS on a v6 socket: handshake, ALPN, preface and one unary reply,
// with the certificate carrying the address the client dialled. The name the assembly checks
// and the address the socket reaches are the same string here, so this case says nothing
// about associating two different spellings of one peer -- `dial_reaches` owns that, and it
// needs a name that resolves to the address, which this fixture cannot assume of `localhost`
// on every host. The provider is named because it is the one that compares an address at all;
// mbedTLS refuses every address, which the refusal cases below assert.
TEST(TlsIpv6Test, ServesH2OverTheV6Loopback) {
    if (!tinyrpc::test::has_ipv6_loopback()) {
        GTEST_SKIP() << "no IPv6 loopback on this host";
    }
    if (tinyrpc::tls::find_capabilities("openssl") == nullptr) {
        GTEST_SKIP() << "this binary carries no OpenSSL provider";
    }
    tinyrpc::test::PemFiles material("tls-v6", tinyrpc::test::kIpSanCertificate,
                                     tinyrpc::test::kIpSanKey);
    ASSERT_TRUE(material.ok());

    Endpoint endpoint(server_settings("openssl", material.certificate(), material.key()));
    ASSERT_TRUE(endpoint.ok()) << tinyrpc::to_string(endpoint.error());

    const Expected<tinyrpc::tls::Assembly> assembly =
        tinyrpc::tls::make_assembly(client_settings("openssl", material.anchors(), "::1", true));
    ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());

    Client client;
    client.set_tls(assembly.value());
    const Expected<void> connected = client.connect("::1", endpoint.port());
    ASSERT_TRUE(connected.has_value()) << tinyrpc::to_string(connected.error());
    EXPECT_EQ(client.negotiated_protocol(), tinyrpc::tls::ALPN_H2)
        << "the negotiation, not the port, is what makes this an h2 endpoint";

    const Buffer request = text("ping");
    const auto result = client.unary("/echo/Echo", request.view());
    ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
    EXPECT_EQ(result.value().status, GrpcStatus::Ok);
    EXPECT_EQ(result.value().message, "echo:ping");
}

// The rule's refusal side, and the one every provider agrees on: a certificate that names
// only `localhost` cannot vouch for the address `::1`, so a verifying client dialling the
// address is refused. Before this case a client could pass no name at all and accept the
// same certificate for any host; the address is the same mistake in another spelling.
TEST(TlsIpv6Test, RefusesAV6LiteralNoCertificateNames) {
    if (!tinyrpc::test::has_ipv6_loopback()) {
        GTEST_SKIP() << "no IPv6 loopback on this host";
    }
    for (std::string_view provider : tinyrpc::tls::available_providers()) {
        SCOPED_TRACE(std::string(provider));
        tinyrpc::test::PemFiles material("tls-v6-dns", tinyrpc::test::kCertificate,
                                         tinyrpc::test::kPrivateKey);
        ASSERT_TRUE(material.ok());

        Endpoint endpoint(server_settings(provider, material.certificate(), material.key()));
        ASSERT_TRUE(endpoint.ok()) << tinyrpc::to_string(endpoint.error());

        const Expected<tinyrpc::tls::Assembly> assembly =
            tinyrpc::tls::make_assembly(client_settings(provider, material.anchors(), "::1", true));
        ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());

        Client client;
        client.set_tls(assembly.value());
        const Expected<void> connected = client.connect("::1", endpoint.port());
        EXPECT_FALSE(connected.has_value())
            << "a certificate that carries no iPAddress entry must not vouch for an address";
    }
}

// The other address in the same certificate is not the one asked for: `::2` is absent, so the
// same handshake that succeeds above is refused here. One pair of files, two verdicts -- which
// is what makes the comparison, rather than the chain, the reason for the difference.
TEST(TlsIpv6Test, RefusesANeighbouringAddressTheCertificateDoesNotCarry) {
    if (!tinyrpc::test::has_ipv6_loopback()) {
        GTEST_SKIP() << "no IPv6 loopback on this host";
    }
    if (tinyrpc::tls::find_capabilities("openssl") == nullptr) {
        GTEST_SKIP() << "this binary carries no OpenSSL provider";
    }
    tinyrpc::test::PemFiles material("tls-v6-ipsan-n", tinyrpc::test::kIpSanCertificate,
                                     tinyrpc::test::kIpSanKey);
    ASSERT_TRUE(material.ok());

    Endpoint endpoint(server_settings("openssl", material.certificate(), material.key()));
    ASSERT_TRUE(endpoint.ok()) << tinyrpc::to_string(endpoint.error());

    const Expected<tinyrpc::tls::Assembly> assembly =
        tinyrpc::tls::make_assembly(client_settings("openssl", material.anchors(), "::2", true));
    ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());

    Client client;
    client.set_tls(assembly.value());
    EXPECT_FALSE(client.connect("::1", endpoint.port()).has_value())
        << "an address the certificate does not carry must not be accepted";
}

// The documented escape hatch, on an address: with the name check off the chain is all that
// is compared, and the handshake completes. This is the only way to reach an endpoint by an
// address the certificate cannot vouch for, and it has to be asked for in the configuration
// rather than happen because the client forgot a name.
TEST(TlsIpv6Test, ChecksOnlyTheChainWhenTheNameIsNotCompared) {
    if (!tinyrpc::test::has_ipv6_loopback()) {
        GTEST_SKIP() << "no IPv6 loopback on this host";
    }
    for (std::string_view provider : tinyrpc::tls::available_providers()) {
        SCOPED_TRACE(std::string(provider));
        tinyrpc::test::PemFiles material("tls-v6-chain", tinyrpc::test::kCertificate,
                                         tinyrpc::test::kPrivateKey);
        ASSERT_TRUE(material.ok());

        Endpoint endpoint(server_settings(provider, material.certificate(), material.key()));
        ASSERT_TRUE(endpoint.ok()) << tinyrpc::to_string(endpoint.error());

        const Expected<tinyrpc::tls::Assembly> assembly = tinyrpc::tls::make_assembly(
            client_settings(provider, material.anchors(), "::1", false));
        ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());

        Client client;
        client.set_tls(assembly.value());
        const Expected<void> connected = client.connect("::1", endpoint.port());
        ASSERT_TRUE(connected.has_value()) << tinyrpc::to_string(connected.error());
        EXPECT_EQ(client.negotiated_protocol(), tinyrpc::tls::ALPN_H2);

        const Buffer request = text("chain-only");
        const auto result = client.unary("/echo/Echo", request.view());
        ASSERT_TRUE(result.has_value()) << tinyrpc::to_string(result.error());
        EXPECT_EQ(result.value().message, "echo:chain-only");
    }
}
