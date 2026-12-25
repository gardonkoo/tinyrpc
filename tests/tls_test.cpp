// End to end: a real unary call over a real record layer.
//
// Everything below is the ordinary server and channel — the only difference from the plain
// tests is a transport factory on each side. That is the point of the seam: if these pass,
// TLS is wired and not just built.
//
// The certificate is embedded rather than generated at test time, because a test that shells
// out to `openssl req` cannot run in a sandbox without it, and one that generates a key at
// run time is a flaky test that occasionally loses a race with itself. It is self signed,
// CN=localhost, valid for ten years, and worthless outside these tests.

#include <gtest/gtest.h>

#include "tls_fixture.hpp"

#include <cerrno>  // IWYU pragma: keep
#include <chrono>  // IWYU pragma: keep
#include <cstdio>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/socket_handle.hpp"
#include "tinyrpc/net/tls/registry.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/net/tls/tls_options.hpp"
#include "tinyrpc/net/tls/tls_transport.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::rpc::RpcChannel;
using tinyrpc::rpc::RpcServer;
using tinyrpc::test::CertificateFiles;
using tinyrpc::test::client_settings;
using tinyrpc::test::PemFiles;
using tinyrpc::test::server_settings;
using tinyrpc::tls::HandshakeStatus;

// The certificate and key on disk, removed when the fixture goes away. Both backends load
// PEM by path, so a test cannot avoid touching the filesystem; it can avoid colliding with
// another run, hence the pid in the name.
Expected<Buffer> echo(std::string_view method, BufferView request) {
    if (method != "Call") {
        return ErrorCode::METHOD_NOT_FOUND;
    }
    Buffer response;
    response.append(std::string_view("secured:"));
    response.append(request);
    return response;
}

// A backend the binary was built without must be refused at startup. If this ever passes,
// the registry is guessing instead of reporting.
TEST(TlsRegistryTest, RefusesAProviderTheBinaryDoesNotCarry) {
    CertificateFiles files;
    ASSERT_TRUE(files.ok());

    tinyrpc::tls::TlsSettings settings = server_settings("not-a-provider", files);
    const auto context = tinyrpc::tls::make_context(settings);
    ASSERT_FALSE(context.has_value());
    EXPECT_EQ(context.error(), ErrorCode::NOT_SUPPORTED);
}

// The same verdict for a caller that never reads an INI: a client context that verifies the
// chain with no name to compare is refused where it is built, and the two options that make
// it legal are the only way past it.
TEST(TlsRegistryTest, RefusesAVerifyingClientWithNoServerName) {
    CertificateFiles files;
    ASSERT_TRUE(files.ok());

    for (std::string_view provider : tinyrpc::tls::available_providers()) {
        SCOPED_TRACE(std::string(provider));
        tinyrpc::tls::TlsSettings settings = client_settings(provider, files);
        settings.options.server_name.clear();
        const auto refused = tinyrpc::tls::make_context(settings);
        ASSERT_FALSE(refused.has_value()) << "a chain-only client has to say so explicitly";
        EXPECT_EQ(refused.error(), ErrorCode::INVALID_ARGUMENT);

        settings.options.verify_hostname = false;
        EXPECT_TRUE(tinyrpc::tls::make_context(settings).has_value());
    }
}

TEST(TlsRegistryTest, ListsTheProvidersTheBinaryCarries) {
    const std::vector<std::string_view> providers = tinyrpc::tls::available_providers();
    ASSERT_FALSE(providers.empty());
    for (std::string_view name : providers) {
        // Printed as well as asserted: the CI job greps these lines to tell "both backends
        // are in this binary" from "one of them was silently dropped by the linker", and a
        // bare assertion cannot say which one went missing.
        std::printf("tls provider: %.*s\n", static_cast<int>(name.size()), name.data());
        EXPECT_NE(tinyrpc::tls::find_capabilities(name), nullptr);
    }
}

// The test that matters: one unary call, over the record layer, for every backend this
// binary carries. A build with a single backend runs it once; a build with both runs it
// twice against the same code path, which is what "the choice is a run time decision" means
// in practice.
TEST(TlsEndToEndTest, CarriesAUnaryCallOverEveryProvider) {
    CertificateFiles files;
    ASSERT_TRUE(files.ok());

    const std::vector<std::string_view> providers = tinyrpc::tls::available_providers();
    ASSERT_FALSE(providers.empty());
    for (std::string_view provider : providers) {
        SCOPED_TRACE(std::string(provider));

        const auto server_context = tinyrpc::tls::make_context(server_settings(provider, files));
        ASSERT_TRUE(server_context.has_value());
        const auto client_context = tinyrpc::tls::make_context(client_settings(provider, files));
        ASSERT_TRUE(client_context.has_value());

        RpcServer::Options options;
        options.connections.transport_factory =
            tinyrpc::tls::make_transport_factory(server_context.value());
        RpcServer server(1, options);
        ASSERT_TRUE(server.register_service("Echo", echo).has_value());
        ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
        server.start_background();

        RpcChannel channel("127.0.0.1", server.port());
        channel.set_transport_factory(tinyrpc::tls::make_transport_factory(client_context.value()));

        const auto answer =
            channel.call("Echo", "Call", BufferView(std::string_view("ping")), 5000);
        if (!answer.has_value()) {
            ADD_FAILURE() << "call failed with " << tinyrpc::to_string(answer.error());
        } else {
            const std::string got(reinterpret_cast<const char*>(answer->view().data()),
                                  answer->view().size());
            EXPECT_EQ(got, "secured:ping");
        }

        channel.close();
        server.stop();
    }
}

// A reply far past the record merge limit: the body keeps its own records and still arrives
// byte for byte. The payload is incompressible on purpose, so this stays a big frame whether
// or not a compressor was negotiated.
TEST(TlsEndToEndTest, CarriesALargeReplyOverEveryProvider) {
    CertificateFiles files;
    ASSERT_TRUE(files.ok());

    std::string body;
    std::uint32_t state = 12345;
    for (std::size_t index = 0; index < 8192; ++index) {
        state = state * 1103515245U + 12345U;
        body.push_back(static_cast<char>((state >> 16) & 0xFFU));
    }

    const std::vector<std::string_view> providers = tinyrpc::tls::available_providers();
    ASSERT_FALSE(providers.empty());
    for (std::string_view provider : providers) {
        SCOPED_TRACE(std::string(provider));

        const auto server_context = tinyrpc::tls::make_context(server_settings(provider, files));
        ASSERT_TRUE(server_context.has_value());
        const auto client_context = tinyrpc::tls::make_context(client_settings(provider, files));
        ASSERT_TRUE(client_context.has_value());

        RpcServer::Options options;
        options.connections.transport_factory =
            tinyrpc::tls::make_transport_factory(server_context.value());
        RpcServer server(1, options);
        ASSERT_TRUE(server.register_service("Echo", echo).has_value());
        ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
        server.start_background();

        RpcChannel channel("127.0.0.1", server.port());
        channel.set_transport_factory(tinyrpc::tls::make_transport_factory(client_context.value()));

        const auto answer = channel.call("Echo", "Call", BufferView(std::string_view(body)), 8000);
        if (!answer.has_value()) {
            ADD_FAILURE() << "call failed with " << tinyrpc::to_string(answer.error());
        } else {
            const std::string got(reinterpret_cast<const char*>(answer->view().data()),
                                  answer->view().size());
            EXPECT_EQ(got, "secured:" + body);
        }

        channel.close();
        server.stop();
    }
}

// The other half of the guarantee: a plaintext client against a TLS listener must fail, not
// negotiate down. A server that answered cleartext here would be the exact failure mode that
// makes people distrust "TLS is enabled".
TEST(TlsEndToEndTest, RefusesAPlaintextClient) {
    CertificateFiles files;
    ASSERT_TRUE(files.ok());

    const std::string_view provider = tinyrpc::tls::available_providers().front();
    const auto server_context = tinyrpc::tls::make_context(server_settings(provider, files));
    ASSERT_TRUE(server_context.has_value());

    RpcServer::Options options;
    options.connections.transport_factory =
        tinyrpc::tls::make_transport_factory(server_context.value());
    RpcServer server(1, options);
    ASSERT_TRUE(server.register_service("Echo", echo).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    // No transport factory: the channel speaks TCP and the server expects a ClientHello.
    RpcChannel channel("127.0.0.1", server.port());
    const auto answer = channel.call("Echo", "Call", BufferView(std::string_view("clear")), 1500);
    EXPECT_FALSE(answer.has_value());

    channel.close();
    server.stop();
}

// ---- the failure matrix of #150 ------------------------------------------------------
//
// What a peer check is for, case by case, on every provider the binary carries. These drive
// the two sessions against each other over a real socket pair instead of through a server:
// the question is what the handshake decides, and a listener in the middle would put the
// answer behind a call that can fail for a dozen other reasons.

// One handshake, driven the way the transport drives it: whatever an engine owes goes out,
// then both are asked again. Loopback makes every exchange immediate, so no reactor is
// needed -- only a bound, so a broken case fails instead of hanging the suite. The bound
// counts idle rounds instead of seconds, each of which waits up to 5 ms on the socket, so it
// is roughly twenty seconds of complete silence before a case gives up.
struct Handshake {
    HandshakeStatus server = HandshakeStatus::InProgress;
    HandshakeStatus client = HandshakeStatus::InProgress;
    std::string server_saw;  // what the server read from the client's certificate
    std::string client_saw;  // what the client read from the server's certificate
};

Handshake run_handshake(tinyrpc::tls::Context& server_context,
                        tinyrpc::tls::Context& client_context) {
    // The handshake is a conversation over two sockets, so a round that has nothing to say has
    // to wait for the peer rather than ask again at once: a loop that only counted iterations
    // spent its whole budget in a few microseconds on a loaded runner and reported a handshake
    // that never got its turn as one the peers refused. The budget is wall clock for the same
    // reason -- the verdict has to mean "these two peers will not agree", not "this machine was
    // busy", and a refusal still settles in microseconds.
    constexpr auto HANDSHAKE_TIMEOUT = std::chrono::seconds(5);
    const auto deadline = std::chrono::steady_clock::now() + HANDSHAKE_TIMEOUT;
    Handshake state;

    // Everything down to the first handshake() is fixture plumbing, and it used to answer with the
    // default state on any failure -- which the case below reads as "these two peers will not
    // agree". A macOS run reported exactly that while nothing had been refused, so each step now
    // names itself if it is the one that failed.
    const auto listener = tinyrpc::create_tcp_listener("127.0.0.1", 0);
    if (!listener.has_value()) {
        ADD_FAILURE() << "the fixture could not listen: "
                      << std::string(tinyrpc::to_string(listener.error()));
        return state;
    }
    const auto port = tinyrpc::bound_port(listener->get());
    if (!port.has_value()) {
        ADD_FAILURE() << "the fixture could not read the port it bound";
        return state;
    }
    auto dialed = tinyrpc::connect_tcp("127.0.0.1", port.value());
    if (!dialed.has_value()) {
        ADD_FAILURE() << "the fixture could not dial its own listener: "
                      << std::string(tinyrpc::to_string(dialed.error()));
        return state;
    }
    // The one step of the plumbing with a timing of its own: a dial that reported success is
    // established, but BSD hands that connection to the listener on its own schedule, so accept()
    // can find an empty queue on a machine where connect() has already returned. Having a
    // connection to accept is what the wait is for, so it is one wait against the case's own
    // budget and then one accept -- not a retry loop that hides which of the two gave up.
    constexpr int LISTENER_WAIT_MS =
        static_cast<int>(std::chrono::milliseconds(HANDSHAKE_TIMEOUT).count());
    const int listener_ready =
        tinyrpc::wait_socket_ready(listener->get(), true, false, LISTENER_WAIT_MS);
    if (listener_ready <= 0) {
        ADD_FAILURE() << (listener_ready == 0
                              ? "the fixture's own dial never reached its listener"
                              : "the fixture could not watch its listener for a connection");
        return state;
    }
    auto accepted = tinyrpc::accept_connection(listener->get());
    if (!accepted.has_value()) {
        ADD_FAILURE() << "the listener reported a connection but accepted none: "
                      << std::string(tinyrpc::to_string(accepted.error()));
        return state;
    }

    std::unique_ptr<tinyrpc::tls::Session> server =
        server_context.create(std::move(accepted.value()));
    std::unique_ptr<tinyrpc::tls::Session> client =
        client_context.create(std::move(dialed.value()));
    if (!server || !client) {
        ADD_FAILURE() << "the fixture could not start a session on the pair it built";
        return state;
    }

    while (std::chrono::steady_clock::now() < deadline) {
        for (tinyrpc::tls::Session* session : {server.get(), client.get()}) {
            HandshakeStatus& status = session == server.get() ? state.server : state.client;
            if (status != HandshakeStatus::InProgress) {
                continue;
            }
            status = session->handshake();
            while (session->pending_output() != 0) {
                if (session->flush_pending() <= 0) {
                    break;
                }
            }
        }
        if (state.server != HandshakeStatus::InProgress &&
            state.client != HandshakeStatus::InProgress) {
            break;
        }
        if (state.server == HandshakeStatus::Failed || state.client == HandshakeStatus::Failed) {
            break;
        }
        // Both are still in flight with nothing left to write, so the next flight of records
        // has to come from the peer. Blocking here for a few milliseconds is what turns the
        // wait into a wait instead of a spin; a side that has already settled is not waited on.
        if (state.client == HandshakeStatus::InProgress) {
            (void)tinyrpc::wait_socket_ready(client->fd(), true, true, 5);
        }
        if (state.server == HandshakeStatus::InProgress) {
            (void)tinyrpc::wait_socket_ready(server->fd(), true, true, 5);
        }
    }
    if (state.server == HandshakeStatus::Done) {
        state.server_saw = server->peer_identity();
    }
    if (state.client == HandshakeStatus::Done) {
        state.client_saw = client->peer_identity();
    }
    return state;
}

tinyrpc::tls::TlsSettings server_for(std::string_view provider, const std::string& chain,
                                     const std::string& key, bool require_client,
                                     const std::string& anchors = {}) {
    tinyrpc::tls::TlsSettings settings;
    settings.enabled = true;
    settings.provider = std::string(provider);
    settings.options.role = tinyrpc::tls::Role::Server;
    settings.options.certificate_chain = chain;
    settings.options.private_key = key;
    settings.options.verify_peer = false;
    settings.options.require_client_certificate = require_client;
    settings.options.trusted_ca = anchors;
    return settings;
}

tinyrpc::tls::TlsSettings client_for(std::string_view provider, const std::string& anchors,
                                     std::string_view server_name, bool verify_hostname,
                                     const std::string& chain = {}, const std::string& key = {}) {
    tinyrpc::tls::TlsSettings settings;
    settings.enabled = true;
    settings.provider = std::string(provider);
    settings.options.role = tinyrpc::tls::Role::Client;
    settings.options.trusted_ca = anchors;
    settings.options.verify_peer = true;
    settings.options.verify_hostname = verify_hostname;
    settings.options.server_name = std::string(server_name);
    settings.options.certificate_chain = chain;
    settings.options.private_key = key;
    return settings;
}

// A certificate for another host, signed by an anchor the client trusts: the chain is fine
// and the name is not, which is the case a chain-only check would wave through.
TEST(TlsVerifyMatrixTest, RefusesACertificateForAnotherHost) {
    PemFiles other("other-host", tinyrpc::test::kOtherHostCertificate,
                   tinyrpc::test::kOtherHostKey);
    ASSERT_TRUE(other.ok());

    for (std::string_view provider : tinyrpc::tls::available_providers()) {
        SCOPED_TRACE(std::string(provider));
        const auto server_context = tinyrpc::tls::make_context(
            server_for(provider, other.certificate(), other.key(), false));
        ASSERT_TRUE(server_context.has_value());
        const auto client_context =
            tinyrpc::tls::make_context(client_for(provider, other.anchors(), "localhost", true));
        ASSERT_TRUE(client_context.has_value());

        const Handshake state = run_handshake(*server_context.value(), *client_context.value());
        EXPECT_NE(state.client, HandshakeStatus::Done)
            << "a certificate for another host must not be accepted";
    }
}

// The escape hatch, on the same pair of files: with the name check off the chain is all that
// is compared, and the handshake completes. One pair of files, two opposite verdicts -- which
// is what makes the option, rather than an absent one, the reason for the difference.
TEST(TlsVerifyMatrixTest, AcceptsAnotherHostWhenTheNameIsNotCompared) {
    PemFiles other("other-host", tinyrpc::test::kOtherHostCertificate,
                   tinyrpc::test::kOtherHostKey);
    ASSERT_TRUE(other.ok());

    for (std::string_view provider : tinyrpc::tls::available_providers()) {
        SCOPED_TRACE(std::string(provider));
        const auto server_context = tinyrpc::tls::make_context(
            server_for(provider, other.certificate(), other.key(), false));
        ASSERT_TRUE(server_context.has_value());
        const auto client_context =
            tinyrpc::tls::make_context(client_for(provider, other.anchors(), "localhost", false));
        ASSERT_TRUE(client_context.has_value());

        const Handshake state = run_handshake(*server_context.value(), *client_context.value());
        EXPECT_EQ(state.client, HandshakeStatus::Done)
            << "chain-only is the documented way to accept a name that cannot be checked";
        EXPECT_EQ(state.client_saw, "other.example");
    }
}

TEST(TlsVerifyMatrixTest, RefusesAnExpiredCertificate) {
    PemFiles expired("expired", tinyrpc::test::kExpiredCertificate, tinyrpc::test::kExpiredKey);
    ASSERT_TRUE(expired.ok());

    for (std::string_view provider : tinyrpc::tls::available_providers()) {
        SCOPED_TRACE(std::string(provider));
        const auto server_context = tinyrpc::tls::make_context(
            server_for(provider, expired.certificate(), expired.key(), false));
        ASSERT_TRUE(server_context.has_value());
        const auto client_context =
            tinyrpc::tls::make_context(client_for(provider, expired.anchors(), "localhost", true));
        ASSERT_TRUE(client_context.has_value());

        const Handshake state = run_handshake(*server_context.value(), *client_context.value());
        EXPECT_NE(state.client, HandshakeStatus::Done)
            << "an expired certificate is refused by the chain check";
    }
}

TEST(TlsVerifyMatrixTest, RefusesACertificateFromAnUntrustedCa) {
    CertificateFiles trusted;
    ASSERT_TRUE(trusted.ok());
    PemFiles untrusted("untrusted", tinyrpc::test::kUntrustedCertificate,
                       tinyrpc::test::kUntrustedKey);
    ASSERT_TRUE(untrusted.ok());

    for (std::string_view provider : tinyrpc::tls::available_providers()) {
        SCOPED_TRACE(std::string(provider));
        // The server's certificate is a valid, correctly named chain of its own; the client
        // simply does not trust its issuer, which is the whole difference from the host case.
        const auto server_context = tinyrpc::tls::make_context(
            server_for(provider, untrusted.certificate(), untrusted.key(), false));
        ASSERT_TRUE(server_context.has_value());
        const auto client_context = tinyrpc::tls::make_context(
            client_for(provider, trusted.certificate(), "localhost", true));
        ASSERT_TRUE(client_context.has_value());

        const Handshake state = run_handshake(*server_context.value(), *client_context.value());
        EXPECT_NE(state.client, HandshakeStatus::Done)
            << "an anchor the client does not carry must not be accepted";
    }
}

TEST(TlsVerifyMatrixTest, RequiresAClientCertificateWhenAsked) {
    CertificateFiles ca;
    ASSERT_TRUE(ca.ok());

    for (std::string_view provider : tinyrpc::tls::available_providers()) {
        SCOPED_TRACE(std::string(provider));
        const auto server_context = tinyrpc::tls::make_context(
            server_for(provider, ca.certificate(), ca.key(), true, ca.certificate()));
        ASSERT_TRUE(server_context.has_value());
        // A client with no certificate at all: the server demanded one, so the handshake
        // cannot finish. Without the demand the same client is the ordinary case above.
        const auto client_context =
            tinyrpc::tls::make_context(client_for(provider, ca.certificate(), "localhost", true));
        ASSERT_TRUE(client_context.has_value());

        const Handshake state = run_handshake(*server_context.value(), *client_context.value());
        EXPECT_NE(state.server, HandshakeStatus::Done)
            << "a server that demands a certificate must not finish without one";
    }
}

// The identity half: what `peer_identity()` reports has to be the same shape from both
// providers, because an authorization link reads it and cannot know which backend ran.
TEST(TlsVerifyMatrixTest, ReportsTheClientIdentityFromBothProviders) {
    CertificateFiles ca;
    ASSERT_TRUE(ca.ok());
    PemFiles client_certificate("client", tinyrpc::test::kClientCertificate,
                                tinyrpc::test::kClientKey);
    ASSERT_TRUE(client_certificate.ok());

    for (std::string_view provider : tinyrpc::tls::available_providers()) {
        SCOPED_TRACE(std::string(provider));
        const auto server_context = tinyrpc::tls::make_context(
            server_for(provider, ca.certificate(), ca.key(), true, ca.certificate()));
        ASSERT_TRUE(server_context.has_value());
        const auto client_context = tinyrpc::tls::make_context(
            client_for(provider, ca.certificate(), "localhost", true,
                       client_certificate.certificate(), client_certificate.key()));
        ASSERT_TRUE(client_context.has_value());

        const Handshake state = run_handshake(*server_context.value(), *client_context.value());
        EXPECT_EQ(state.server, HandshakeStatus::Done);
        EXPECT_EQ(state.client, HandshakeStatus::Done);
        EXPECT_EQ(state.server_saw, "client.example")
            << "both providers must report the CN of the peer certificate";
        EXPECT_EQ(state.client_saw, "localhost");
    }
}

// A scatter write, seen from the engine. Both providers turn one call into one record, so
// this is the seam that decides how many records a frame costs.
class RecordingSession final : public tinyrpc::tls::Session {
public:
    tinyrpc::NativeSocket fd() const noexcept override { return tinyrpc::INVALID_NATIVE_SOCKET; }

    tinyrpc::tls::HandshakeStatus handshake() override {
        return tinyrpc::tls::HandshakeStatus::Done;
    }

    std::ptrdiff_t read(tinyrpc::MutableBufferView) override {
        errno = EAGAIN;
        return -1;
    }

    std::ptrdiff_t write(tinyrpc::BufferView source) override {
        ++writes;
        sizes.push_back(source.size());
        if (!accepts.empty()) {
            const std::ptrdiff_t scripted = accepts.front();
            accepts.pop_front();
            if (scripted <= 0) {
                errno = EAGAIN;
                return scripted;
            }
            handed.append(reinterpret_cast<const char*>(source.data()),
                          static_cast<std::size_t>(scripted));
            return scripted;
        }
        handed.append(reinterpret_cast<const char*>(source.data()), source.size());
        return static_cast<std::ptrdiff_t>(source.size());
    }

    std::ptrdiff_t flush_pending() override { return 0; }

    std::size_t pending_output() const override { return 0; }

    std::string peer_identity() const override { return std::string(); }

    void shutdown() noexcept override {}

    std::deque<std::ptrdiff_t> accepts;
    std::vector<std::size_t> sizes;
    std::string handed;
    std::size_t writes = 0;
};

TEST(TlsScatterTest, MergesASmallFrameIntoOneRecord) {
    auto session = std::make_unique<RecordingSession>();
    RecordingSession* fake = session.get();
    tinyrpc::tls::TlsTransport transport(std::move(session));
    const tinyrpc::BufferView parts[2] = {tinyrpc::BufferView(std::string_view("prefix")),
                                          tinyrpc::BufferView(std::string_view("body"))};

    EXPECT_EQ(transport.write_scatter(parts, 2), 10);
    // One record for the whole frame, with the parts in the order they were handed over.
    EXPECT_EQ(fake->writes, 1U);
    EXPECT_EQ(fake->handed, "prefixbody");
}

TEST(TlsScatterTest, WritesALargeBodyAsItsOwnRecord) {
    auto session = std::make_unique<RecordingSession>();
    RecordingSession* fake = session.get();
    tinyrpc::tls::TlsTransport transport(std::move(session));
    const std::string body(4096, 'x');
    const tinyrpc::BufferView parts[2] = {tinyrpc::BufferView(std::string_view("prefix")),
                                          tinyrpc::BufferView(std::string_view(body))};

    EXPECT_EQ(transport.write_scatter(parts, 2), 4102);
    // Above the merge limit the body keeps its own record instead of being copied.
    EXPECT_EQ(fake->writes, 2U);
    ASSERT_EQ(fake->sizes.size(), 2U);
    EXPECT_EQ(fake->sizes[0], 6U);
    EXPECT_EQ(fake->sizes[1], 4096U);
    EXPECT_EQ(fake->handed, std::string("prefix") + body);
}

TEST(TlsScatterTest, ReportsNothingAcceptedWhenTheEngineIsFull) {
    auto session = std::make_unique<RecordingSession>();
    RecordingSession* fake = session.get();
    fake->accepts.push_back(0);
    tinyrpc::tls::TlsTransport transport(std::move(session));
    const tinyrpc::BufferView parts[2] = {tinyrpc::BufferView(std::string_view("prefix")),
                                          tinyrpc::BufferView(std::string_view("body"))};

    // The caller keeps both parts and retries after the socket drains.
    EXPECT_EQ(transport.write_scatter(parts, 2), 0);
    EXPECT_EQ(fake->writes, 1U);
    EXPECT_TRUE(fake->handed.empty());
}

}  // namespace
