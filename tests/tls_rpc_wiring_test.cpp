// The RPC plane over the record layer, wired the way this issue asks for it: one assembly on the
// server, one on the channel, nothing else.
//
// Before this, both sides had to hand over a `transport_factory` built from a context they built
// themselves -- which is why `[tls] enabled = true` governed neither.

#include "gtest/gtest.h"

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "tls_fixture.hpp"

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/tls/assembly.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/net/tls/registry.hpp"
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
using tinyrpc::tls::Assembly;
using tinyrpc::tls::make_assembly;

std::string_view first_provider() {
    const std::vector<std::string_view> providers = tinyrpc::tls::available_providers();
    return providers.empty() ? std::string_view{} : providers.front();
}

Assembly server_assembly(const tinyrpc::test::CertificateFiles& files, std::string_view provider) {
    const auto assembly = make_assembly(tinyrpc::test::server_settings(provider, files));
    return assembly.has_value() ? assembly.value() : Assembly{};
}

Assembly client_assembly(const tinyrpc::test::CertificateFiles& files, std::string_view provider) {
    const auto assembly = make_assembly(tinyrpc::test::client_settings(provider, files));
    return assembly.has_value() ? assembly.value() : Assembly{};
}

Expected<Buffer> echo(std::string_view /*method*/, BufferView request) {
    std::string reply = "secured:";
    reply.append(reinterpret_cast<const char*>(request.data()), request.size());
    Buffer out;
    out.append(reply.data(), reply.size());
    return out;
}

TEST(RpcTlsWiringTest, CarriesACallFromTheTwoAssembliesAlone) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    tinyrpc::test::CertificateFiles files;
    ASSERT_TRUE(files.ok());

    RpcServer::Options options;
    options.tls = server_assembly(files, provider);
    ASSERT_TRUE(options.tls.enabled()) << "the [tls] section did not resolve";

    RpcServer server(1, options);
    ASSERT_TRUE(server.register_service("Echo", echo).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    // Dialled by address against a certificate that names `localhost`: an address literal is
    // exempt from the name check, which is what makes that deployment work.
    RpcChannel channel("127.0.0.1", server.port());
    channel.set_tls(client_assembly(files, provider));

    const auto answer = channel.call("Echo", "Call", BufferView(std::string_view("ping")), 5000);
    if (!answer.has_value()) {
        ADD_FAILURE() << "call over TLS failed with " << tinyrpc::to_string(answer.error());
    } else {
        const std::string got(reinterpret_cast<const char*>(answer->view().data()),
                              answer->view().size());
        EXPECT_EQ(got, "secured:ping");
    }

    channel.close();
    server.stop();
}

TEST(RpcTlsWiringTest, RefusesToStartWithBothARecordLayerAndAnAssembly) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    tinyrpc::test::CertificateFiles files;
    ASSERT_TRUE(files.ok());

    RpcServer::Options options;
    options.tls = server_assembly(files, provider);
    ASSERT_TRUE(options.tls.enabled());
    const auto context =
        tinyrpc::tls::make_context(tinyrpc::test::server_settings(provider, files));
    ASSERT_TRUE(context.has_value());
    options.connections.transport_factory = tinyrpc::tls::make_transport_factory(context.value());

    RpcServer server(1, options);
    ASSERT_TRUE(server.register_service("Echo", echo).has_value());
    const auto started = server.start("127.0.0.1", 0);
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST(RpcTlsWiringTest, RefusesADialWithBothARecordLayerAndAnAssembly) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    tinyrpc::test::CertificateFiles files;
    ASSERT_TRUE(files.ok());

    RpcServer::Options options;
    options.tls = server_assembly(files, provider);
    ASSERT_TRUE(options.tls.enabled());
    RpcServer server(1, options);
    ASSERT_TRUE(server.register_service("Echo", echo).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    // Two sources on the dialling side is refused before the handshake, for the same reason the
    // server refuses to start with both: the channel cannot tell which one the caller meant.
    const auto context =
        tinyrpc::tls::make_context(tinyrpc::test::client_settings(provider, files));
    ASSERT_TRUE(context.has_value());
    RpcChannel channel("127.0.0.1", server.port());
    channel.set_tls(client_assembly(files, provider));
    channel.set_transport_factory(tinyrpc::tls::make_transport_factory(context.value()));

    const auto answer = channel.call("Echo", "Call", BufferView(std::string_view("ping")), 5000);
    ASSERT_FALSE(answer.has_value());
    EXPECT_EQ(answer.error(), ErrorCode::INVALID_ARGUMENT);

    channel.close();
    server.stop();
}

}  // namespace
