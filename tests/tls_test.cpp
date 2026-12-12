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

#include <unistd.h>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/net/epoll_reactor.hpp"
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

constexpr char kCertificate[] = R"pem(-----BEGIN CERTIFICATE-----
MIIDHzCCAgegAwIBAgIUbTBRB5MowNNHje03ktlFjnHD7PkwDQYJKoZIhvcNAQEL
BQAwFDESMBAGA1UEAwwJbG9jYWxob3N0MB4XDTI2MTIxMjE4MDMzMloXDTM2MTIw
OTE4MDMzMlowFDESMBAGA1UEAwwJbG9jYWxob3N0MIIBIjANBgkqhkiG9w0BAQEF
AAOCAQ8AMIIBCgKCAQEA15tVHSeJ4xH6ue7f/pDGhiguOJv2to+X91dVO/OwTzNr
0LDmwOMVFsFe0fIiugLB98xh6x98R8tc/zYcppz0EZl5AWxGBi07hIZhg+0WP7KQ
+hxRSF8065dH1cwyYlO0xsA/B9VA1K4+9RH9fiPMHM2p7nxGOhqHWaGLpg5TyRGo
IPZHeoAMyU0Lv15FXytPirT73r/x55iiMBw0NG4HD7DACDGcM4cAWXwWgwuh2+0m
YpLr5Jh3CGdXpekTESUMSXVam8bP75/bxYNlxByXDekPPpleeDeB0z/figvGxtmo
q4ehQ1UqizhUYZAJQ7bGohkXZNlaR2ShsBOGjFC5VwIDAQABo2kwZzAdBgNVHQ4E
FgQUCYLs4JHnBwRS46mf512P/fbvHmUwHwYDVR0jBBgwFoAUCYLs4JHnBwRS46mf
512P/fbvHmUwDwYDVR0TAQH/BAUwAwEB/zAUBgNVHREEDTALgglsb2NhbGhvc3Qw
DQYJKoZIhvcNAQELBQADggEBAGSRL5spUuB9Q2CHBTQFdkcHuWwMWwUNbyTQ2qLn
1lni2mIacOnoSqOAnHOj16q65GVul+F/xS6vdJ6eRuhdW0oZktwubR8CxOeextW4
rbL4Y7Nvjctf415O0sZChhC1nuMM0vIFDiLgPF0Vm0YBCp8tMwT2RU2mzAOgUHM8
9eIXO799BKCAtRpvASRrQB6+3YfUTEM7G4gGstX8yvQa+Sxey0cJMAfJvcP7uNue
mIUMULiGS2kvufAGLOyeNNWBsrfcQsviS8Bl9bE/qD8HfVA+iZoOYQPd9r4dEwBT
chBEDSnTfzqOajBVJSUu9NOibowuNGtYzTCieEsTZvec5cE=
-----END CERTIFICATE-----
)pem";

constexpr char kPrivateKey[] = R"pem(-----BEGIN PRIVATE KEY-----
MIIEvgIBADANBgkqhkiG9w0BAQEFAASCBKgwggSkAgEAAoIBAQDXm1UdJ4njEfq5
7t/+kMaGKC44m/a2j5f3V1U787BPM2vQsObA4xUWwV7R8iK6AsH3zGHrH3xHy1z/
NhymnPQRmXkBbEYGLTuEhmGD7RY/spD6HFFIXzTrl0fVzDJiU7TGwD8H1UDUrj71
Ef1+I8wczanufEY6GodZoYumDlPJEagg9kd6gAzJTQu/XkVfK0+KtPvev/HnmKIw
HDQ0bgcPsMAIMZwzhwBZfBaDC6Hb7SZikuvkmHcIZ1el6RMRJQxJdVqbxs/vn9vF
g2XEHJcN6Q8+mV54N4HTP9+KC8bG2airh6FDVSqLOFRhkAlDtsaiGRdk2VpHZKGw
E4aMULlXAgMBAAECggEAGv0jEA2Kpsrxs2P3KWWJWZ0eqWVp4lENOR/3LRRZu0BO
PFxjNj1MFCzL0sStm3024e71SY+yaJud84XG27Bao6KuJq3IAi6X/FnZ9mqvgJ+4
otD398g7K/Z5k9tbaeWH2TfoFpyXi0ft3Og4mW6ftpykAJS73GVvu0ThNz3PN87s
EaTdhlqDaixEKbKCfwqSrhXqoL1OtFm1qpyf7KMy+NNfNXodqhQohpBmDZ+Kf6GL
wLB56ICcyG8S2xyUgHdlsgLTS2hwc0tVhPI9t72fFaG1453solrLWeRXVuN3ejl6
kh0Gn+4jQjYEyaOb76xHpZCM0DF7Txy2QhsnTegF4QKBgQD6zleNwTiaT4vvO8tz
OnXV5CaFYwQ4qweY9YIo7yre4lgofe7TXXN6ySraMUcNz7AkRrNQilVhtVlJwzwf
2oVNMfktgsgKIKe9sLmoHqVUXaw9W7+YjXAldopWjR7QBdleZMMICzd0TXtrt8eA
wqdqfWz9hQC4EFkZNgBtgct2JwKBgQDcEmFWwPGuQ8yq8ppLNCn0FKbiicHLeKfQ
yfDKBZ60l0nh9auxdQr712qWI4Na2mF/EcQglzC0aK9QxiPdniAm+6zQ62bbqSJN
hpTWSfXolGXxZL6TKGLOCxsUyB8ZjB6WM67Imdv6B5EbT2OmBAs1w+h410a7Y8hj
U73Hh8JRUQKBgQDoR6Iezwy1HWbkMeTC2ym25o4miwWl1gA7UWUytA5oTgiHt9ow
NyR0W0ssuOati+P+NNxtgzCARYxkHETa228Jh3bXB4BsoMG5lKrdYUSNVhPm38oa
ZyOuDpMghaI71q7yFS/rizfYpsnfgV1rituybGc8hKmdzsY16yWKReNBkQKBgFpR
zNM/ErFzr/8E3GA7A3DiPO/Cm9+3ICCnkIRJNC5n3PG40wNcxuo/KcZ+wr053UO6
deTuSBXy1OjwuO2OpSF6rx17T1adnq90qYcdCaivpvsgXrqkm5B2rGGmFGV2xWLd
yUEZLFf8XQh5V6teA3/IbJOTvrrPpAFn7/6A8DZRAoGBAIFydcNX/sJhhN7+6zRv
CHt5XOuvicqTl55pFF70KqWSek+VApHOp927J8zJzVNE27Lro6Ge+zr9rYoTMrYl
sJbxVEXZUqhIffYy48zuCU6fDSZ/kUWoBQ+jH+wYmSUJgZMeRG0h/ff0OxMZE4du
jsS1I4tWq78hHEuP3nJFaKML
-----END PRIVATE KEY-----
)pem";

// The certificate and key on disk, removed when the fixture goes away. Both backends load
// PEM by path, so a test cannot avoid touching the filesystem; it can avoid colliding with
// another run, hence the pid in the name.
class CertificateFiles {
public:
    CertificateFiles() {
        const std::string stem = "/tmp/tinyrpc-tls-test-" + std::to_string(::getpid());
        certificate_path_ = stem + "-cert.pem";
        key_path_ = stem + "-key.pem";
        ok_ = write(certificate_path_, kCertificate) && write(key_path_, kPrivateKey);
    }

    ~CertificateFiles() {
        std::remove(certificate_path_.c_str());
        std::remove(key_path_.c_str());
    }

    CertificateFiles(const CertificateFiles&) = delete;
    CertificateFiles& operator=(const CertificateFiles&) = delete;

    bool ok() const noexcept { return ok_; }
    const std::string& certificate() const noexcept { return certificate_path_; }
    const std::string& key() const noexcept { return key_path_; }

private:
    static bool write(const std::string& path, const char* text) {
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        if (!file) {
            return false;
        }
        file << text;
        return file.good();
    }

    std::string certificate_path_;
    std::string key_path_;
    bool ok_ = false;
};

Expected<Buffer> echo(std::string_view method, BufferView request) {
    if (method != "Call") {
        return ErrorCode::METHOD_NOT_FOUND;
    }
    Buffer response;
    response.append(std::string_view("secured:"));
    response.append(request);
    return response;
}

tinyrpc::tls::TlsSettings server_settings(std::string_view provider,
                                          const CertificateFiles& files) {
    tinyrpc::tls::TlsSettings settings;
    settings.enabled = true;
    settings.provider = std::string(provider);
    settings.options.role = tinyrpc::tls::Role::Server;
    settings.options.certificate_chain = files.certificate();
    settings.options.private_key = files.key();
    // The client in these tests verifies the server; the server does not demand a client
    // certificate, which is the common deployment and the one the capability table has to
    // agree with.
    settings.options.verify_peer = false;
    return settings;
}

tinyrpc::tls::TlsSettings client_settings(std::string_view provider,
                                          const CertificateFiles& files) {
    tinyrpc::tls::TlsSettings settings;
    settings.enabled = true;
    settings.provider = std::string(provider);
    settings.options.role = tinyrpc::tls::Role::Client;
    settings.options.trusted_ca = files.certificate();
    settings.options.verify_peer = true;
    settings.options.server_name = "localhost";
    return settings;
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

}  // namespace
