// What `[tls] ticket_key` buys: a ticket that outlives the process that issued it.
//
// Without a key file the engine wraps tickets in a per-process random key, so every restart --
// every deploy, every pool member -- costs each peer a full handshake. With one, the ticket the
// client holds is still unwrappable by the process that comes next. The file holds exactly one
// key -- rotating means writing a new one -- so after a rotation the old ticket is refused and
// the peer pays a full handshake once.

#include <gtest/gtest.h>

#include "tls_fixture.hpp"

#include <cstdint>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/tls/assembly.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/net/tls/registry.hpp"
#include "tinyrpc/net/tls/session_store.hpp"
#include "tinyrpc/net/tls/tls_options.hpp"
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
using tinyrpc::tls::SessionStore;
using tinyrpc::tls::TlsSettings;

Expected<Buffer> echo(std::string_view /*method*/, BufferView request) {
    std::string reply = "secured:";
    reply.append(reinterpret_cast<const char*>(request.data()), request.size());
    Buffer out;
    out.append(reply.data(), reply.size());
    return out;
}

// The providers these tests run over: every backend that claims it can wrap tickets in a
// deployment key, asked of the registry rather than named, so a build against an engine without
// the support skips these rather than failing them, and the capability bit and the behaviour
// below stay pinned against each other.
std::vector<std::string_view> ticket_key_providers() {
    std::vector<std::string_view> providers;
    for (std::string_view name : tinyrpc::tls::available_providers()) {
        const tinyrpc::tls::Capabilities* capabilities = tinyrpc::tls::find_capabilities(name);
        if (capabilities != nullptr && capabilities->session_reuse &&
            capabilities->session_ticket_key) {
            providers.push_back(name);
        }
    }
    return providers;
}

// One key is 80 bytes written as one line of 160 hex characters: 16 name, 32 AES key, 32 HMAC
// key, which is the layout both backends read.
std::string write_ticket_file(const std::string& name, unsigned char seed) {
    const std::string path = ::testing::TempDir() + name;
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    EXPECT_TRUE(file.is_open()) << path;
    constexpr const char* digits = "0123456789abcdef";
    std::string line;
    line.reserve(160);
    for (int index = 0; index < 80; ++index) {
        const auto byte = static_cast<unsigned char>(seed + index);
        line.push_back(digits[byte >> 4]);
        line.push_back(digits[byte & 0x0f]);
    }
    file << line << "\n";
    return path;
}

TlsSettings server_with(const tinyrpc::test::CertificateFiles& files, std::string_view provider,
                        const std::string& ticket_key) {
    TlsSettings settings = tinyrpc::test::server_settings(provider, files);
    settings.options.ticket_key = ticket_key;
    return settings;
}

std::unique_ptr<RpcServer> start_server(const TlsSettings& settings, std::uint16_t port = 0) {
    RpcServer::Options options;
    const auto assembly = make_assembly(settings);
    if (!assembly.has_value()) {
        ADD_FAILURE() << "the [tls] section did not resolve: "
                      << tinyrpc::to_string(assembly.error());
        return nullptr;
    }
    options.tls = assembly.value();
    if (!options.tls.enabled()) {
        ADD_FAILURE() << "the [tls] section resolved to disabled";
        return nullptr;
    }
    auto server = std::make_unique<RpcServer>(1, options);
    if (!server->register_service("Echo", echo).has_value()) {
        ADD_FAILURE() << "could not register the service";
        return nullptr;
    }
    if (!server->start("127.0.0.1", port).has_value()) {
        ADD_FAILURE() << "could not start the listener";
        return nullptr;
    }
    server->start_background();
    return server;
}

void dial(std::uint16_t port, const Assembly& shared, int calls) {
    RpcChannel channel("127.0.0.1", port);
    channel.set_tls(shared);
    for (int index = 0; index < calls; ++index) {
        const auto answer =
            channel.call("Echo", "Call", BufferView(std::string_view("ping")), 5000);
        if (!answer.has_value()) {
            ADD_FAILURE() << "call over TLS failed with " << tinyrpc::to_string(answer.error());
            return;
        }
        const std::string got(reinterpret_cast<const char*>(answer->view().data()),
                              answer->view().size());
        EXPECT_EQ(got, "secured:ping");
    }
    channel.close();
}

// The whole point of the file, in five dials: the first cannot resume, the second does after a
// restart on the same key, a rotation makes the ticket it issued unusable once (a full
// handshake, not a failure), the next dial to the rotated key resumes again, and a key nobody
// holds anymore falls back to a full handshake instead of failing it.
void check_ticket_key_lifecycle(const tinyrpc::test::CertificateFiles& files,
                                std::string_view provider) {
    const std::string prefix = std::string(provider) + "_";
    const std::string first = write_ticket_file(prefix + "tinyrpc_tickets_first.key", 0x11);
    const std::string rotated = write_ticket_file(prefix + "tinyrpc_tickets_rotated.key", 0x33);
    const std::string retired_free =
        write_ticket_file(prefix + "tinyrpc_tickets_retired.key", 0x77);

    // One client handle for every phase: the store is what carries the material across, and a
    // process that reconnects after a deploy has exactly one of these.
    const auto client = make_assembly(tinyrpc::test::client_settings(provider, files));
    ASSERT_TRUE(client.has_value()) << tinyrpc::to_string(client.error());
    const Assembly& shared = client.value();
    ASSERT_NE(shared.client_store(), nullptr);

    // Every phase restarts the server on the same address: the session store keys material by
    // the whole peer identity including the port, because the same host on another port is
    // another server. A restart is the same server coming back, so it keeps its port.
    std::uint16_t port = 0;
    const auto start_on = [&](const std::string& key) {
        auto server = start_server(server_with(files, provider, key), port);
        if (server != nullptr) {
            port = server->port();
        }
        return server;
    };

    {
        const auto server = start_on(first);
        ASSERT_NE(server, nullptr);
        dial(server->port(), shared, 2);
        server->stop();
    }
    EXPECT_EQ(shared.client_store()->counters().full, 1U);
    EXPECT_EQ(shared.client_store()->counters().resumed, 0U)
        << "the first dial has nothing to resume";

    {
        const auto server = start_on(first);
        ASSERT_NE(server, nullptr);
        dial(server->port(), shared, 1);
        server->stop();
    }
    EXPECT_EQ(shared.client_store()->counters().resumed, 1U)
        << "a second process holding the same key has to accept the ticket it never issued";

    {
        const auto server = start_on(rotated);
        ASSERT_NE(server, nullptr);
        dial(server->port(), shared, 1);
        server->stop();
    }
    EXPECT_EQ(shared.client_store()->counters().full, 2U)
        << "a rotated key does not accept tickets wrapped in the old one";
    EXPECT_EQ(shared.client_store()->counters().resumed, 1U);

    {
        const auto server = start_on(rotated);
        ASSERT_NE(server, nullptr);
        dial(server->port(), shared, 1);
        server->stop();
    }
    EXPECT_EQ(shared.client_store()->counters().resumed, 2U)
        << "the ticket the rotated key issued resumes on the next dial";

    {
        const auto server = start_on(retired_free);
        ASSERT_NE(server, nullptr);
        dial(server->port(), shared, 1);
        server->stop();
    }
    EXPECT_EQ(shared.client_store()->counters().full, 3U)
        << "a key the client's ticket was not wrapped in means a full handshake, not a failure";
    EXPECT_EQ(shared.client_store()->counters().resumed, 2U);
}

TEST(TlsTicketKeyTest, ATicketOutlivesTheServerThatIssuedIt) {
    const std::vector<std::string_view> providers = ticket_key_providers();
    if (providers.empty()) {
        GTEST_SKIP() << "no provider in this build can install a deployment ticket key";
    }
    for (std::string_view provider : providers) {
        SCOPED_TRACE(std::string(provider));
        tinyrpc::test::CertificateFiles files;
        ASSERT_TRUE(files.ok());
        check_ticket_key_lifecycle(files, provider);
    }
}

// The default is not durable, and the test says so rather than leaving it to be discovered: a
// server with no key file wraps its tickets in a per-process random key, so the next process
// cannot accept them.
TEST(TlsTicketKeyTest, WithoutAKeyFileARestartStartsEveryPeerOver) {
    const std::vector<std::string_view> providers = ticket_key_providers();
    if (providers.empty()) {
        GTEST_SKIP() << "no provider in this build can install a deployment ticket key";
    }
    for (std::string_view provider : providers) {
        SCOPED_TRACE(std::string(provider));
        tinyrpc::test::CertificateFiles files;
        ASSERT_TRUE(files.ok());

        const auto client = make_assembly(tinyrpc::test::client_settings(provider, files));
        ASSERT_TRUE(client.has_value()) << tinyrpc::to_string(client.error());
        const Assembly& shared = client.value();

        for (int round = 0; round < 2; ++round) {
            const auto server = start_server(server_with(files, provider, ""));
            ASSERT_NE(server, nullptr);
            dial(server->port(), shared, 1);
            server->stop();
        }
        EXPECT_EQ(shared.client_store()->counters().full, 2U);
        EXPECT_EQ(shared.client_store()->counters().resumed, 0U)
            << "a per-process key cannot accept a ticket from the process before it";
    }
}

// A file this backend cannot read is a startup failure, not a quiet return to the key the
// operator was trying to replace.
TEST(TlsTicketKeyTest, RefusesAKeyFileItCannotRead) {
    const std::vector<std::string_view> providers = ticket_key_providers();
    if (providers.empty()) {
        GTEST_SKIP() << "no provider in this build can install a deployment ticket key";
    }
    tinyrpc::test::CertificateFiles files;
    ASSERT_TRUE(files.ok());
    for (std::string_view provider : providers) {
        SCOPED_TRACE(std::string(provider));
        const std::string prefix = std::string(provider) + "_";
        const std::string missing = ::testing::TempDir() + prefix + "tinyrpc_tickets_absent.key";
        const auto assembly = make_assembly(server_with(files, provider, missing));
        ASSERT_FALSE(assembly.has_value());
        EXPECT_EQ(assembly.error(), ErrorCode::INVALID_ARGUMENT);

        // Present but truncated: 159 hex characters is not an 80-byte key.
        const std::string short_file = ::testing::TempDir() + prefix + "tinyrpc_tickets_short.key";
        {
            std::ofstream file(short_file, std::ios::binary | std::ios::trunc);
            file << std::string(159, 'a') << "\n";
        }
        const auto truncated = make_assembly(server_with(files, provider, short_file));
        ASSERT_FALSE(truncated.has_value());
        EXPECT_EQ(truncated.error(), ErrorCode::INVALID_ARGUMENT);

        // Two key lines: the format holds one key, and half of what was written cannot silently
        // be read as if the other half were a current key.
        const std::string two_lines =
            write_ticket_file(prefix + "tinyrpc_tickets_two.key", 0x11) + ".two";
        {
            std::ifstream source(::testing::TempDir() + prefix + "tinyrpc_tickets_two.key",
                                 std::ios::binary);
            std::string line;
            std::getline(source, line);
            std::ofstream file(two_lines, std::ios::binary | std::ios::trunc);
            file << line << "\n" << line << "\n";
        }
        const auto layered = make_assembly(server_with(files, provider, two_lines));
        ASSERT_FALSE(layered.has_value());
        EXPECT_EQ(layered.error(), ErrorCode::INVALID_ARGUMENT);

        // A repeated byte is not a key anyone generated from a random source.
        const std::string uniform_file =
            ::testing::TempDir() + prefix + "tinyrpc_tickets_uniform.key";
        {
            std::ofstream file(uniform_file, std::ios::binary | std::ios::trunc);
            file << std::string(160, 'a') << "\n";
        }
        const auto uniform = make_assembly(server_with(files, provider, uniform_file));
        ASSERT_FALSE(uniform.has_value());
        EXPECT_EQ(uniform.error(), ErrorCode::INVALID_ARGUMENT);
    }
}

// Settings built by hand get the answer the INI reader gives: a key under a client is refused
// rather than carried along unused. The reader reports it as CONFIG_VALUE_OUT_OF_RANGE because
// that is a value problem in a file; here there is no file, so it is the settings that are wrong.
TEST(TlsTicketKeyTest, RefusesAKeyOnAClientThatBuiltItsOwnSettings) {
    if (tinyrpc::tls::available_providers().empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    tinyrpc::test::CertificateFiles files;
    ASSERT_TRUE(files.ok());

    TlsSettings settings = tinyrpc::test::client_settings("openssl", files);
    settings.options.ticket_key = write_ticket_file("tinyrpc_tickets_client.key", 0x41);
    const auto assembly = make_assembly(settings);
    ASSERT_FALSE(assembly.has_value());
    EXPECT_EQ(assembly.error(), ErrorCode::INVALID_ARGUMENT);
}

// A key file is only meaningful where the backend can install it: the capability bit and the
// behaviour stay pinned against each other in both directions.
TEST(TlsTicketKeyTest, EveryBackendThatClaimsTheKeyAcceptsIt) {
    for (std::string_view name : tinyrpc::tls::available_providers()) {
        const tinyrpc::tls::Capabilities* capabilities = tinyrpc::tls::find_capabilities(name);
        ASSERT_NE(capabilities, nullptr);
        tinyrpc::test::CertificateFiles files;
        ASSERT_TRUE(files.ok());
        const std::string path = write_ticket_file("tinyrpc_tickets_caps.key", 0x21);
        const auto assembly = make_assembly(server_with(files, name, path));
        if (capabilities->session_ticket_key) {
            EXPECT_TRUE(assembly.has_value())
                << std::string(name) << ": "
                << (assembly.has_value() ? std::string() : tinyrpc::to_string(assembly.error()));
        } else {
            ASSERT_FALSE(assembly.has_value());
            EXPECT_EQ(assembly.error(), ErrorCode::NOT_SUPPORTED);
        }
    }
}

}  // namespace
