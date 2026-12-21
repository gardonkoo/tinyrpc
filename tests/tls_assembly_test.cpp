// A startup as a test: an INI document goes in, a listener that speaks TLS comes out.
//
// The library pieces were already covered one by one -- the section parses (#146), the context
// is correct per provider (#149, #150). What was never covered is the sentence in between,
// which is the one a deployment actually writes: "read this document and give me a server".
// That is `make_assembly`.

#include <gtest/gtest.h>

#include "tls_fixture.hpp"

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "tinyrpc/config/ini.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/tls/assembly.hpp"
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
using tinyrpc::config::IniDocument;
using tinyrpc::rpc::RpcChannel;
using tinyrpc::rpc::RpcServer;
using tinyrpc::test::CertificateFiles;
using tinyrpc::tls::Assembly;
using tinyrpc::tls::make_assembly;

Expected<Buffer> echo(std::string_view method, BufferView request) {
    if (method != "Call") {
        return ErrorCode::METHOD_NOT_FOUND;
    }
    Buffer response;
    response.append(std::string_view("secured:"));
    response.append(request);
    return response;
}

// The document `docs/config_spec.md` tells an operator to write, with this run's certificate
// on disk. Built as text rather than as a `TlsSettings` on purpose: the assertion is that the
// file format reaches a listener, and a settings object would skip the step worth testing.
std::string server_document(const CertificateFiles& files, std::string_view provider) {
    std::string text;
    text += "[tls]\n";
    text += "enabled = true\n";
    text += "provider = " + std::string(provider) + "\n";
    text += "role = server\n";
    text += "certificate_chain = " + files.certificate() + "\n";
    text += "private_key = " + files.key() + "\n";
    text += "verify_peer = false\n";
    return text;
}

std::string client_document(const CertificateFiles& files, std::string_view provider) {
    std::string text;
    text += "[tls]\n";
    text += "enabled = true\n";
    text += "provider = " + std::string(provider) + "\n";
    text += "role = client\n";
    text += "trusted_ca = " + files.certificate() + "\n";
    text += "verify_peer = true\n";
    text += "server_name = localhost\n";
    return text;
}

// A document that switches TLS off is not an error and not a null pointer: it is an assembly
// that says so, with an empty factory, so one startup path can serve both modes.
TEST(TlsAssemblyTest, StartsPlaintextWhenTheDocumentSaysSo) {
    const auto document = IniDocument::parse("[tls]\nenabled = false\nprovider = openssl\n");
    ASSERT_TRUE(document.has_value()) << tinyrpc::to_string(document.error());

    const auto assembly = make_assembly(document.value());
    ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());
    EXPECT_FALSE(assembly->enabled());
    EXPECT_EQ(assembly->context(), nullptr);
    EXPECT_FALSE(static_cast<bool>(assembly->server_factory()));
    EXPECT_EQ(assembly->describe(), "tls=off");
}

// And a process that never heard of `[tls]` reads the same way: no section, no TLS, no error.
TEST(TlsAssemblyTest, TreatsADocumentWithoutTheSectionAsPlaintext) {
    const auto document = IniDocument::parse("[server]\nport = 0\n");
    ASSERT_TRUE(document.has_value()) << tinyrpc::to_string(document.error());

    const auto assembly = make_assembly(document.value());
    ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());
    EXPECT_FALSE(assembly->enabled());
    EXPECT_EQ(assembly->context(), nullptr);
}

// The refusal that used to be a silent plaintext listener: the document asks for a backend
// this binary does not carry. Not a warning, not a fallback -- an error the caller must stop on.
TEST(TlsAssemblyTest, RefusesAProviderTheBinaryDoesNotCarry) {
    CertificateFiles files;
    ASSERT_TRUE(files.ok());

    const auto document = IniDocument::parse(server_document(files, "not-a-provider"));
    ASSERT_TRUE(document.has_value()) << tinyrpc::to_string(document.error());

    const auto assembly = make_assembly(document.value());
    ASSERT_FALSE(assembly.has_value()) << "an uncarriable provider must not start a listener";
    EXPECT_EQ(assembly.error(), ErrorCode::NOT_SUPPORTED);
}

// The same verdict for a section that parses but cannot be honoured: a verifying client with no
// name to compare (#150). The error keeps its own code rather than collapsing into "TLS failed",
// because the operator's fix differs.
TEST(TlsAssemblyTest, PropagatesASectionThatDoesNotResolve) {
    CertificateFiles files;
    ASSERT_TRUE(files.ok());

    std::string text = client_document(files, tinyrpc::tls::available_providers().front());
    const std::string name_line = "server_name = localhost\n";
    text.erase(text.find(name_line), name_line.size());
    const auto document = IniDocument::parse(text);
    ASSERT_TRUE(document.has_value()) << tinyrpc::to_string(document.error());

    const auto assembly = make_assembly(document.value());
    ASSERT_FALSE(assembly.has_value());
    EXPECT_EQ(assembly.error(), ErrorCode::CONFIG_KEY_NOT_FOUND);
}

// A misspelled key is a startup error in this section, and `make_assembly` must not lose that
// verdict on the way out.
TEST(TlsAssemblyTest, PropagatesAnUnknownKeyInTheSection) {
    const auto document =
        IniDocument::parse("[tls]\nenabled = true\nrole = server\ncertificate_chn = /tmp/x.pem\n");
    ASSERT_TRUE(document.has_value()) << tinyrpc::to_string(document.error());

    const auto assembly = make_assembly(document.value());
    ASSERT_FALSE(assembly.has_value());
    EXPECT_EQ(assembly.error(), ErrorCode::CONFIG_PARSE_ERROR);
}

// The whole reason the context is held in a `shared_ptr`: the local `Assembly` a startup builds
// is gone by the time the first connection arrives, and the factory has to keep working anyway.
// This carries a real unary call after the value that produced the factory was destroyed.
TEST(TlsAssemblyTest, ServesWithTheFactoryAfterTheAssemblyIsGone) {
    CertificateFiles files;
    ASSERT_TRUE(files.ok());

    const std::vector<std::string_view> providers = tinyrpc::tls::available_providers();
    ASSERT_FALSE(providers.empty());
    const std::string_view provider = providers.front();

    std::function<std::unique_ptr<tinyrpc::Transport>(tinyrpc::FdGuard)> server_factory;
    std::shared_ptr<tinyrpc::tls::Context> client_context;
    {
        const auto server_doc = IniDocument::parse(server_document(files, provider));
        ASSERT_TRUE(server_doc.has_value()) << tinyrpc::to_string(server_doc.error());
        auto server_assembly = make_assembly(server_doc.value());
        ASSERT_TRUE(server_assembly.has_value()) << tinyrpc::to_string(server_assembly.error());
        EXPECT_TRUE(server_assembly->enabled());
        ASSERT_NE(server_assembly->context(), nullptr);
        EXPECT_NE(server_assembly->describe().find("tls=" + std::string(provider)),
                  std::string::npos);
        server_factory = server_assembly->server_factory();

        const auto client_doc = IniDocument::parse(client_document(files, provider));
        ASSERT_TRUE(client_doc.has_value()) << tinyrpc::to_string(client_doc.error());
        auto client_assembly = make_assembly(client_doc.value());
        ASSERT_TRUE(client_assembly.has_value()) << tinyrpc::to_string(client_assembly.error());
        // The client-side accessor arrives with #158; the context it will hand back is this one.
        client_context = client_assembly->context();
    }
    ASSERT_TRUE(static_cast<bool>(server_factory));
    ASSERT_NE(client_context, nullptr);

    RpcServer::Options options;
    options.connections.transport_factory = server_factory;
    RpcServer server(1, options);
    ASSERT_TRUE(server.register_service("Echo", echo).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    RpcChannel channel("127.0.0.1", server.port());
    channel.set_transport_factory(tinyrpc::tls::make_transport_factory(client_context));

    const auto answer = channel.call("Echo", "Call", BufferView(std::string_view("ping")), 5000);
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

// The settings-based entry point, for callers that never read an INI: every backend the binary
// carries resolves, and the assembly reports the same configuration it was built from.
TEST(TlsAssemblyTest, AssemblesEveryProviderFromSettings) {
    CertificateFiles files;
    ASSERT_TRUE(files.ok());

    for (std::string_view provider : tinyrpc::tls::available_providers()) {
        SCOPED_TRACE(std::string(provider));
        const auto assembly = make_assembly(tinyrpc::test::server_settings(provider, files));
        ASSERT_TRUE(assembly.has_value()) << tinyrpc::to_string(assembly.error());
        EXPECT_TRUE(assembly->enabled());
        EXPECT_EQ(assembly->role(), tinyrpc::tls::Role::Server);
        EXPECT_NE(assembly->context(), nullptr);
        EXPECT_TRUE(static_cast<bool>(assembly->server_factory()));
    }

    tinyrpc::tls::TlsSettings disabled;
    const auto off = make_assembly(disabled);
    ASSERT_TRUE(off.has_value());
    EXPECT_FALSE(off->enabled());
}

}  // namespace
