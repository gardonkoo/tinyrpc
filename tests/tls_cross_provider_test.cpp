// Cross-provider resumption: the session one backend stores has to be accepted by the other
// backend's server, and the other way around.
//
// Two libraries can each resume against themselves and still disagree with each other about
// what a resumable ticket means. This file drives every client/server pair the build carries:
// same-backend pairs prove each library's own path, mixed pairs prove the ticket a client keeps
// is an opaque blob the issuing server understands regardless of which library is holding the
// other side of the connection.
//
// Only TLS 1.2 tickets take part here: the bundled mbedTLS has TLS 1.3 switched off, so a mixed
// pair has to agree on 1.2, and 1.2 is the version whose ticket arrives inside the handshake.
// A backend that cannot resume is not a valid half of a pair and is left out; a build carrying
// fewer than two resuming backends skips the matrix rather than inventing a second backend.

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
#include "tinyrpc/net/tls/session_store.hpp"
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
using tinyrpc::tls::SessionStore;

Expected<Buffer> echo(std::string_view /*method*/, BufferView request) {
    std::string reply = "secured:";
    reply.append(reinterpret_cast<const char*>(request.data()), request.size());
    Buffer out;
    out.append(reply.data(), reply.size());
    return out;
}

struct ProviderPair {
    std::string client;
    std::string server;
};

std::vector<std::string> resuming_providers() {
    std::vector<std::string> names;
    for (std::string_view name : tinyrpc::tls::available_providers()) {
        const Capabilities* capabilities = tinyrpc::tls::find_capabilities(name);
        if (capabilities != nullptr && capabilities->session_reuse) {
            names.emplace_back(name);
        }
    }
    return names;
}

std::vector<ProviderPair> provider_pairs() {
    const std::vector<std::string> providers = resuming_providers();
    std::vector<ProviderPair> pairs;
    for (const std::string& client : providers) {
        for (const std::string& server : providers) {
            pairs.push_back(ProviderPair{client, server});
        }
    }
    if (pairs.empty()) {
        pairs.push_back(ProviderPair{"", ""});
    }
    return pairs;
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

class TlsCrossProviderTest : public ::testing::TestWithParam<ProviderPair> {};

TEST_P(TlsCrossProviderTest, TheSecondConnectionToTheSamePeerResumes) {
    const ProviderPair& pair = GetParam();
    if (pair.client.empty() || pair.server.empty()) {
        GTEST_SKIP() << "this build carries fewer than two providers that can resume a session";
    }
    SCOPED_TRACE(pair.client + " client -> " + pair.server + " server");
    tinyrpc::test::CertificateFiles files;
    ASSERT_TRUE(files.ok());

    RpcServer::Options options;
    const auto server_assembly = make_assembly(tinyrpc::test::server_settings(pair.server, files));
    ASSERT_TRUE(server_assembly.has_value()) << tinyrpc::to_string(server_assembly.error());
    options.tls = server_assembly.value();
    ASSERT_TRUE(options.tls.enabled());

    RpcServer server(1, options);
    ASSERT_TRUE(server.register_service("Echo", echo).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    const auto client_assembly = make_assembly(tinyrpc::test::client_settings(pair.client, files));
    ASSERT_TRUE(client_assembly.has_value()) << tinyrpc::to_string(client_assembly.error());
    const Assembly& shared = client_assembly.value();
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

INSTANTIATE_TEST_SUITE_P(ProviderPairs, TlsCrossProviderTest, ::testing::ValuesIn(provider_pairs()),
                         [](const ::testing::TestParamInfo<ProviderPair>& info) {
                             if (info.param.client.empty() || info.param.server.empty()) {
                                 return std::string("NoResumingProviders");
                             }
                             return info.param.client + "_client__" + info.param.server + "_server";
                         });

}  // namespace
