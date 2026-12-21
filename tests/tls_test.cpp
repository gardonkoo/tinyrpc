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
#include <cstdio>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "tinyrpc/error_code.hpp"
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
using tinyrpc::test::server_settings;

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
