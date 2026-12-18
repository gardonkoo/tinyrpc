#ifndef TINYRPC_TEST_TLS_FIXTURE_HPP
#define TINYRPC_TEST_TLS_FIXTURE_HPP

// One self signed certificate for every TLS test in this tree. Embedded rather than
// generated at test time: a test that shells out to `openssl req` cannot run in a sandbox
// without it, and one that generates a key at run time is a flaky test waiting for a race
// with itself. CN=localhost, valid for ten years, worthless outside these tests.
//
// It lives in a header so the RPC transport test and the HTTP plane tests load the same
// material: two copies of a certificate drift, and the day they do the failure looks like
// a protocol bug.

#include "test_socket_compat.hpp"

#include <cstdio>
#include <fstream>
#include <string>
#include <string_view>

#include "tinyrpc/net/tls/tls_options.hpp"

namespace tinyrpc::test {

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

class CertificateFiles {
public:
    CertificateFiles() {
        const std::string stem = "tinyrpc-tls-test-" + std::to_string(tinyrpc::test::process_id());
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

inline tinyrpc::tls::TlsSettings server_settings(std::string_view provider,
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

inline tinyrpc::tls::TlsSettings client_settings(std::string_view provider,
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

}  // namespace tinyrpc::test

#endif  // TINYRPC_TEST_TLS_FIXTURE_HPP
