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

// ---- #165: an address is a name too -------------------------------------------------
//
// One pair whose subjectAltName carries addresses as well as a name: DNS:localhost,
// IP:127.0.0.1 and IP:::1. It exists because a client dialling an IP literal has no name to
// compare, and the rule #150 landed (an IP literal is compared against the iPAddress entries)
// is only worth what a certificate carrying those entries proves. Same ten-year window as the
// pair above.
//
// kIpSanCertificate
constexpr char kIpSanCertificate[] = R"pem(-----BEGIN CERTIFICATE-----
MIIDODCCAiCgAwIBAgIUEKb2CL2tVoAqDZ/4Wluq6MeuhaYwDQYJKoZIhvcNAQEL
BQAwFDESMBAGA1UEAwwJbG9jYWxob3N0MB4XDTI2MTIyMzA1NTIxNVoXDTM2MTIy
MDA1NTIxNVowFDESMBAGA1UEAwwJbG9jYWxob3N0MIIBIjANBgkqhkiG9w0BAQEF
AAOCAQ8AMIIBCgKCAQEAsZroiwEpPgcUyq2HUes6gHDIj7rNGG7sEUlloLedTKWi
69hXFKYDF0S2EepT+vggWu51Xj+B5+IjKdlPVj1Ht4NY3SQPNsSVq5KOqesLbZxE
tC2qk6BSXBJMc8MO7vBxKfpGGLfRxemBDXS9yNgmpF+OM9OJZZMLnHOVjxlC7l6b
Zj3Rfn2BGcn203qJ2Myx7u4u9y4gWtO9UlLZCEA4RnY+3cIR4G3U0o2lZKCvSX5L
lffOSQdn2J0gxUNHMHioSU59DacgVqIwaJxfb005FuLtvmVUrwXE1MN/fyWBnuKB
V9qSDcxIBgEh4Af+RUsJCWUMh013xOc+XtqeLPgWIwIDAQABo4GBMH8wHQYDVR0O
BBYEFK6QvJNR7+2oWNTK63q9ecW0ec5RMB8GA1UdIwQYMBaAFK6QvJNR7+2oWNTK
63q9ecW0ec5RMA8GA1UdEwEB/wQFMAMBAf8wLAYDVR0RBCUwI4IJbG9jYWxob3N0
hwR/AAABhxAAAAAAAAAAAAAAAAAAAAABMA0GCSqGSIb3DQEBCwUAA4IBAQAMnCkx
QZws1sxCza974joJetc/ylwO+5N+N8yS8wHCVonFAJz3GOUUPLdQ70uKGaKQ62za
1rAiWyBoz4lTV8Js1Npmqv2WRItAUvKtU4BYyXCpyasNxJiF/15OoDHY5JXtlmrG
M5Z5Yf5/tkynP4mRzxq5IA2S65CxwXK6F9XBGI+7Hn8xqG9s9Cjjyqxg7OM+5CuA
lqEHzz2s0rsLFKaGaoBXChReGIjj9jqxURglOn9HEToSv5gpkUVzLnUWd05sIkLY
nnDbg1I6vc1bEkN//D74QwQW3efaW3N44O2u5r9G+XhMANNEDEIW3pn9MjaJ66cw
63PhIWi2jMKvym0o
-----END CERTIFICATE-----)pem";
constexpr char kIpSanKey[] = R"pem(-----BEGIN PRIVATE KEY-----
MIIEvAIBADANBgkqhkiG9w0BAQEFAASCBKYwggSiAgEAAoIBAQCxmuiLASk+BxTK
rYdR6zqAcMiPus0YbuwRSWWgt51MpaLr2FcUpgMXRLYR6lP6+CBa7nVeP4Hn4iMp
2U9WPUe3g1jdJA82xJWrko6p6wttnES0LaqToFJcEkxzww7u8HEp+kYYt9HF6YEN
dL3I2CakX44z04llkwucc5WPGULuXptmPdF+fYEZyfbTeonYzLHu7i73LiBa071S
UtkIQDhGdj7dwhHgbdTSjaVkoK9JfkuV985JB2fYnSDFQ0cweKhJTn0NpyBWojBo
nF9vTTkW4u2+ZVSvBcTUw39/JYGe4oFX2pINzEgGASHgB/5FSwkJZQyHTXfE5z5e
2p4s+BYjAgMBAAECggEAS/VhsVmsxt+Gb+xpbIq7OYWC8Z3F68Y85mPKuELvXoGU
vWOIUsdxmPkFGYJrqnGGfP1xav6kU4Uu3s4XFV4eFwlw7xtl+ll3XarPozJob9ee
tqS1SHAP6VrWIchx0ZU6AOcOJbIwYIGudQ/Rv11aoYBQtC+rmqqaE66Hb20xZ/qN
o/wrobSZIBfguym4rUDFOnt/VI8Dzr+HQDXZh9LhFBW+MxZZhv5qTVmQq9sxNvK5
LMtdFnM9i/pT5ugX5hN1YNXAp6yy6+86YGoCH+VYGTaZ/L9Vm+W9aXj/BdLNFiNN
WxxphbfLR2Swh/iLzgxy4yWrpX5I4OxfjgtLgB4BqQKBgQDi2ibNuoyivgWFnRg0
MyaX9zXnmQf1SSyG1yXqL8quR4qLeHeR65rYJf+KyiNENsW/JZ+llM05QtiUCJew
BVJHNBAaiPvNMNc3vNkUPXOl6neF6JjnM98xW6SOskYtA1/bw8q3AxRwsMhJ4sFt
MSSYQoXAqW47sFsT+FakKulaPwKBgQDIbN+pIsVXIdfjiz9dPwyekrmo3cRT88QA
VOWDHr77SWoRXukv3x+tbPqNvo8XOi2AKKkZqbrhdeu3ARRX3Qmv5HOu0JLcMD/N
jjHNjCXECDeubIrWZO9hT4FgOGIaclCuvpkpTgTtUwxwFPCIO246yKzyISriGvKe
pYKL+73jHQKBgHjs3xh1o/gwoRLrffZ9ecoyLlrpmXNocULjt0NR/JHQcwsLyXlQ
hXdJMiJSxF/dbqYJMUP7wTYP6xFmTy22eHiaSSdL9CYaLe95TKJca6R7CwGnzrIY
VZajCmJCp+Pg0517jjjmfGPh6LJyHLfPJXnApDniV2+b/8DydYUHluLTAoGAZCZj
LLT/PybeJgmyw/l5aNOQil0meXzZeAD0Hq0CabaplbyDcTRhM9u8549NGSItElk/
Bl/VzkuKWYvkinMdIBNb6wK2H+jMOP7QzBE33djtWe9LAQ62vz1nPJlwDB8LSgZb
qlQeCijxkiAkgS6RSjZ0lRkVwJ4Olk/GCATnQdECgYBvkbJqK9DGITazWTiR8/gL
dgUoKO+fPU/ZrEWtjZ8OYbAu67AgGsriv7laixHdOc+JZ5n3ogCsJ+2bRDucv7iB
mAfd2HBY3sqtmZ2Ova7Ynf1mW5M33JoR2uUsFNRE/dPovK374H+f2lGPmv+yLivK
OeaUW/sWtWrddNnvm57vLg==
-----END PRIVATE KEY-----)pem";

// ---- the #150 matrix ---------------------------------------------------------------
//
// Four more pairs, for the cases a peer check exists to catch. Every one of them carries a
// fixed validity window rather than "ten years from whenever this was generated", so an
// expired case cannot quietly become valid again and a valid case cannot rot into a failure
// two years from now. Self signed where the point is the chain, issuer-signed where the point
// is the identity.
//
// kOtherHostCertificate
constexpr char kOtherHostCertificate[] = R"pem(-----BEGIN CERTIFICATE-----
MIIC6zCCAdOgAwIBAgIUKTDOQATMawDnv54yWi4TdJlttbEwDQYJKoZIhvcNAQEL
BQAwGDEWMBQGA1UEAwwNb3RoZXIuZXhhbXBsZTAeFw0yNjAxMDEwMDAwMDBaFw0z
NjAxMDEwMDAwMDBaMBgxFjAUBgNVBAMMDW90aGVyLmV4YW1wbGUwggEiMA0GCSqG
SIb3DQEBAQUAA4IBDwAwggEKAoIBAQCCjGAhF3ksvXe8Z/bGON/KSNIQ94DBm6HW
Ay+oL/uaarHj7K8L/oH/zguVfMYZz619YC3YtDQ9KBgMsD1FeoQJaiqh9iu2rCAD
ld3tSUchQr3SItqzkYlTnlbersLdXVwlVs0zzefgKFWw9KIq/kZA4oS1Vao7i/OL
3TYj9AUmVQxZEdlm5vCaKFl8+RzqLGvKRG9LHaiI+yWv2wSSjXl2Ywwkg2fX1VxP
QNafvy1YYAiPNa53Fowi3ZvJoGkhwZqJk2xOSgdAveBMJviYPseho3zaFixZenKl
rxZpLwwEnvcAktn2ZdGiHXY2qlZy1+a04KxgBrDi/2k1sjYpsfI5AgMBAAGjLTAr
MA8GA1UdEwEB/wQFMAMBAf8wGAYDVR0RBBEwD4INb3RoZXIuZXhhbXBsZTANBgkq
hkiG9w0BAQsFAAOCAQEAVp8WwoPabehTkZEl2HMrceImp+8u/UgQCmkNujoHIXL+
fB5NtiZc4frR0YOKqgVF9K9Pz/NyLLRLIWPAmtmVcExmvhve9MqVn2Ee6l+a1ACL
9TixsGjd9GHqI5+STZq2zE0caTh1qqBzlkodheQs9OAbiNVp+MuH1QLhrIUKY1Ff
lq3NlFnKgS7hA1+zNJGv+yOnPVJtGGv7F18oBfenKSWtLBaKFfdYck0dH6qPCh8K
tBYXegob+DGW906Vyv71Qz9C7TIUGBCy3iE35rZN6hfJDjEtJSL62wXWYl5rLxhI
FES7WbU3gPBMWU9IeqrKRiTH4/NJC4vLfvepXTaaMA==
-----END CERTIFICATE-----
)pem";
constexpr char kOtherHostKey[] = R"pem(-----BEGIN PRIVATE KEY-----
MIIEvAIBADANBgkqhkiG9w0BAQEFAASCBKYwggSiAgEAAoIBAQCCjGAhF3ksvXe8
Z/bGON/KSNIQ94DBm6HWAy+oL/uaarHj7K8L/oH/zguVfMYZz619YC3YtDQ9KBgM
sD1FeoQJaiqh9iu2rCADld3tSUchQr3SItqzkYlTnlbersLdXVwlVs0zzefgKFWw
9KIq/kZA4oS1Vao7i/OL3TYj9AUmVQxZEdlm5vCaKFl8+RzqLGvKRG9LHaiI+yWv
2wSSjXl2Ywwkg2fX1VxPQNafvy1YYAiPNa53Fowi3ZvJoGkhwZqJk2xOSgdAveBM
JviYPseho3zaFixZenKlrxZpLwwEnvcAktn2ZdGiHXY2qlZy1+a04KxgBrDi/2k1
sjYpsfI5AgMBAAECggEAKzwjQAJeorcS9wY1X5uJXhx02aKmdTg+Rjri5yARAyhv
xqzloiLFWfsasgTTNMwnSFz4ggrYPCLRqC4b9K0pGlcbTG1TN9nUdmuFRqcclALf
C794T70Uzmkjmvck2RwovsL7DbuVHhMtof+6z2NL0ARU8BsxWCw22ezGl+yiYfmS
mJ0+wguNLnOY94NoUrSbIEsX3U48C36d8NvLyielkd60Dw0Sfp/CwAS+YBAGt4bG
eh761JbprSy6zcq6SPczFK3nYW3PlL4cMniZJ7r7u0kpoNrBm/1r7sL8XYP0cFDv
mg8b66G1ymgDm8ydx9sO8hzoIQbNZgWhol5Ol//0kwKBgQC3tGmgdTxbXsxV8F9V
K4I6iGj6CdfIsI89d+Bs8Xn74rxOwhRcrGm9sYNwKTbUukb2LJkg6jwA+cyDDILn
iks18aoEWHRhpAdR2ysXbou0mVub8ufK3Q5XPL0QTv2U8YyQtXG6UEjUC1Wghaw2
yR4Rz8SYnnc2uNLt6vmOynXbywKBgQC17KYDLhBVeyLvFwCS4pYwwFMFGvxjg4nU
zICAsFzpEwOeYoJGRV8u+CQdzbJ/WFr+K49TXZ5biDLiEFC5Y/j18Sg9/A9Yz0x4
CUNQLW5RK4ZcyJS5gHGmyu574RE5gKQbg7rngjzj+CYdv3lZSuvZikMV6NB3pgxV
Q/atWS1xiwKBgAtI//wld5G9XxwgahrXU2a5HonNtP3VKteB172Zj/7TTPIhphKT
XOOUVhi7z2x+DQHud3G4Mft1XQTn7dq/eiNUNzeRH4UoCHMU3a7Q0bBEg4YvA+JI
disRxiOMVrOhqxrwqo3hhLfSAm6cB5pN/JTniJI/md84t2x6NN56vYbFAoGAVWlq
s9l/n7J1P01MXqn1G6RgFeiKkGokXv04Y7LpnB/qNgVH5pgRTSsBQeDeKf2gku5+
lwRAIfc69Hn2fGPcchOr8hYSWn7RBxZKPS1nOsK1jYA6mzEbqtRhzVVo0dd8tNJP
APxbfCh4NMU9wtdzDaplPrcUkOgrqCiFevOAa2sCgYBgI3Lz0dmJNHeFUiy/7hLA
4qJr796GLa+WI0/oV0PkidJbtm2oVAAgofKlf5j4JLChq2f2yN9HmToGprHsa4yw
SyetJPVr+vrNB8RyHPUoZXdLOghPiNsB3jQSuMYkJfik63ijwUd6hd5H5vuf05hb
jCwS7uKzM8juGHK2mwqkNw==
-----END PRIVATE KEY-----
)pem";

// kExpiredCertificate
constexpr char kExpiredCertificate[] = R"pem(-----BEGIN CERTIFICATE-----
MIIC3zCCAcegAwIBAgIUM/XIZZ8C3IpD1kDW+4F4K8K15eIwDQYJKoZIhvcNAQEL
BQAwFDESMBAGA1UEAwwJbG9jYWxob3N0MB4XDTIwMDEwMTAwMDAwMFoXDTIxMDEw
MTAwMDAwMFowFDESMBAGA1UEAwwJbG9jYWxob3N0MIIBIjANBgkqhkiG9w0BAQEF
AAOCAQ8AMIIBCgKCAQEAo6PLgtJLWFGsMou9c7shzuku6wBc7xod6sLQ4AXnaW+K
sYBfVLKY48coS4Q7KnHI5qxv2BqfaJ/Ztaba6CG2fTDwf8mFCbEH2YEv3iTzYANc
VFtX74GRz1fk3wQ4Wi5UHRG7IiAZIBv2bneB56MGNYg9e7yywNN2MmuwQOqulH1r
g4YT6H38x3Z21uNibObMqs75tQqd7qFPckY8tOURy4QTHX0AqvbYIj8CxgpeV1Fx
huLB5Y3BDa1IXgPkiVNj9XKcUsR3z09S6uqy26j5ondO5MmcJPOn8MveXKH3+N9m
//7PQNb/AU2x0ITPuDZK+7GPrGR/XttaEDZKREVtqwIDAQABoykwJzAPBgNVHRMB
Af8EBTADAQH/MBQGA1UdEQQNMAuCCWxvY2FsaG9zdDANBgkqhkiG9w0BAQsFAAOC
AQEAXQD0vHMUnPgEppW2zWlpDXWBg6Gj1S+PLEAee17ILuHGCRtOJxbR70fDkDkf
+D4Br31XboFSW5bGg9N8MEyA4nT5jj694vL7wN4aiNhLPcymhB7eINZzbLG+A1CG
KuShe7g1hACL6+zfRL5uscKQ5kxPejgVMTgp0HBZuxi3zlCpIAAyVwNkUB/r5tXT
yBOby8BtF7c2LNQ7yDsBYQ3byg9zEhzix+p6uPCo6vd5g+p05OLm176UtuzP0s3e
djeIH4CV5oytwoZNM4ZRNLeiXwT+DUl5qCJrhFjaaqzhrfpFD+Z3sjkeb2579B3z
ckSqxaeZGQfF1abrk7XHzJnSRQ==
-----END CERTIFICATE-----
)pem";
constexpr char kExpiredKey[] = R"pem(-----BEGIN PRIVATE KEY-----
MIIEvgIBADANBgkqhkiG9w0BAQEFAASCBKgwggSkAgEAAoIBAQCjo8uC0ktYUawy
i71zuyHO6S7rAFzvGh3qwtDgBedpb4qxgF9UspjjxyhLhDsqccjmrG/YGp9on9m1
ptroIbZ9MPB/yYUJsQfZgS/eJPNgA1xUW1fvgZHPV+TfBDhaLlQdEbsiIBkgG/Zu
d4HnowY1iD17vLLA03Yya7BA6q6UfWuDhhPoffzHdnbW42Js5syqzvm1Cp3uoU9y
Rjy05RHLhBMdfQCq9tgiPwLGCl5XUXGG4sHljcENrUheA+SJU2P1cpxSxHfPT1Lq
6rLbqPmid07kyZwk86fwy95coff432b//s9A1v8BTbHQhM+4Nkr7sY+sZH9e21oQ
NkpERW2rAgMBAAECggEAJ/zry3E2RkPXD5cEWdad4WEsPPMewrMgInEu97+ZmDNQ
siWLpjfqkqblWubaSnn5vRzgS+/dioSdf/1hOx6Z6Kff7WpCX2bqYyVlnCRtcMYB
dv/HUljYV9HDtRfj6W2u0le14hXz7dvHcaE0lnVJHCXJ2IX5LJPAK3wTWxm+Rbyn
mZrAbdUIW/qS82oOSm9IVhIZq6uFxZ2scccOwO3CUjM6OdC+8qBmNFPzYbkSQCyr
+gPYbN5Ak1q99VDwlP0nsKNs6ICD9s3FSLAAa72rt1I3oTgh3anw5LVPrnKoeILO
xdWN9wfGY/fXSExdw3rOQCK5egmfUOUn+n+9YHmQmQKBgQDm5d1yycXgHf/Q9UW9
4xmkP8Q4XXid0ooKLM0sIHfBTTI7nopMpHghSRfqchTCTPFMUOYPV1EAdZN6C/wq
tgK9XnULSMmSto2i2ZbJjo311x9lDSGHrTtgJkV8y0TRVYc+/9jwlqIrCLBGeaqG
gHrrSwmZFWVpIGgYdGb+27+mfQKBgQC1bhDRtIHjQnUExL8rAyqcJNxe8Sa3ypOB
UeKfDe/YFDfoQ3PJNy4GTFJ/vYBP2h44goKc5ocXblfGW+UCEBgiA25VBDPj2ELk
qsNryn2SNHZA+ED5qf7s37vYQqoKRyeCYrTPnRY52QZbXjYecbuBiAGxfYv1COir
ETljmy4VRwKBgQClld1Mz6SnR/xIR00/kxi1cMFwRqAUVoOGLoDpD1OyfYDzvouh
0SURgdCz4iI/AVzehPmnsM+3S5p6oROzMZofYhkAAbAFFgPW8MIxQ5lM33x1RIhy
O2pkVq3ohAGTOgnmxSY3y177C50WvXPsR0Ffcg2tCeoTDRl5yCiAxujXJQKBgGlR
x3m0q2HdhkiKXd7+K5IQ48xJeQxgEFiVzFRApuZsdjfiUCiSW6lUTN/ShdXU7I4p
VOD4AZvcdh+z4LDd3uR/0WCQ2/573/kWF/NOzK4+vhbhBfbodA/VoRndORBWVd0e
p4+NxQU3srT/b7MkmpCK/1ClbMWFsmr7yLDFuG6pAoGBAN2WK8mmQui61cO19lmS
OUCIEvnYTiENAa/Zndt56J0szIoYGtyDppmZHsDe7H/vkWke1PJy37FBiwdJQIlR
QFKVX0TOsuHiK0pDKfJx7RYNNljeH8+p54/XoEkpfxyR+0RHT9q2HFRBD7FUoNtA
TsWAzIrLSLXvc5du66R51xLu
-----END PRIVATE KEY-----
)pem";

// kUntrustedCertificate
constexpr char kUntrustedCertificate[] = R"pem(-----BEGIN CERTIFICATE-----
MIIC3zCCAcegAwIBAgIUKU5OWSuyG2Cc+xCb6cL4zARkncEwDQYJKoZIhvcNAQEL
BQAwFDESMBAGA1UEAwwJbG9jYWxob3N0MB4XDTI2MDEwMTAwMDAwMFoXDTM2MDEw
MTAwMDAwMFowFDESMBAGA1UEAwwJbG9jYWxob3N0MIIBIjANBgkqhkiG9w0BAQEF
AAOCAQ8AMIIBCgKCAQEAuT2LImdhxNTMFiRLNuQwGsrBdOJC4VB/VOeLENt+8E5O
bVfxdglqW8vz12hWj9FL8QBBQkSM04hrS9O4ASoztBnl9E+Pdwz+JTJ62ZBfuaSE
ACJQBJrGGdNJJG2Ft5jUQp75jH4L2pXtger40K8sbxwvUVLtPWPruuRkIMLZC7Zx
i2bCRZKtkwK9B111U42svBWp6AGMYuLoAaZUJ5hx8t7p2Luux4XFDcqD7nCuF/Ud
0d/RjpRYnhTq+mg2X4kNdSJapkVOPX2en1q/IxJRR8NKNDYsKGEsEsxNO58U7oqZ
RBQjGq7W2YZV5yF3tlqlKdBEI1KrRPLd3rxNRZcxhQIDAQABoykwJzAPBgNVHRMB
Af8EBTADAQH/MBQGA1UdEQQNMAuCCWxvY2FsaG9zdDANBgkqhkiG9w0BAQsFAAOC
AQEAYPfILeaHDb2qYf+w0WHghAOgov3sX6QnbQZvxC2eDJgL17gY8okqWo9030GZ
SWZHHLln497CLoQR0HKilWJUADiVdzb4e3YvlUK+3F6AiqvsXlXYQhOLZzcdHXwB
+3qrlIYA4MrDf8JYHHtEWMkOoy0TGIgfg3+qNpWbzPRdPID5hOOE4E8t2WfI1E2w
4rYqDWCD6nTVTidlTcKi87CaEREnd/FKoygOEi5mAearp7QUs3VQ2m1fHPAC2FN9
ab1mgEHJMyEszc5mi2XEoe+voXdsd7EJfD4I831k0rzUm3fpS0+gEkl3NZqseLbO
83j2Sqsj6m1a8q9EWowTy9iuWA==
-----END CERTIFICATE-----
)pem";
constexpr char kUntrustedKey[] = R"pem(-----BEGIN PRIVATE KEY-----
MIIEvAIBADANBgkqhkiG9w0BAQEFAASCBKYwggSiAgEAAoIBAQC5PYsiZ2HE1MwW
JEs25DAaysF04kLhUH9U54sQ237wTk5tV/F2CWpby/PXaFaP0UvxAEFCRIzTiGtL
07gBKjO0GeX0T493DP4lMnrZkF+5pIQAIlAEmsYZ00kkbYW3mNRCnvmMfgvale2B
6vjQryxvHC9RUu09Y+u65GQgwtkLtnGLZsJFkq2TAr0HXXVTjay8FanoAYxi4ugB
plQnmHHy3unYu67HhcUNyoPucK4X9R3R39GOlFieFOr6aDZfiQ11IlqmRU49fZ6f
Wr8jElFHw0o0NiwoYSwSzE07nxTuiplEFCMartbZhlXnIXe2WqUp0EQjUqtE8t3e
vE1FlzGFAgMBAAECggEADc7UcLo+aPLTIFwQjo/ANYxjPZ23Y4k3EfKihJ1VSdS5
zDUafB8j4kzX0846FEVYgPybtgoFv1Iza/cPsmfda8bkbmuBzluAaZsThOUvUCy/
DtgqmR/vtVwbtHnvgOnaT07/W2Vykmwg71FpvlCDIj3PxHhHKToqB7KKSNY4DJh/
r8aPyTD/NOJMYPH7ysXYCsCSRtTfN08qe6nzHuSlQW2tIaLmLKhD7SgYtE+0PtSy
+g468imK97gVLR6qG7tBeGpoMt8wVr/gr2FJ3V5g68ldzqKMFt3/asG71LrIad+0
CavUuXXueZBYzvAZlhm29DaRLNP4KGdfVXKjuDVArwKBgQD3ZPdgg8BhEYSLNe0Z
grfDGS9bPdjc//wp9x6womXUANOI6BbgDJovON1/3m1Aid+LLuJbOsPfE7LLLTdL
aQ1K6krgt4Os1rmqNO+ebZnq0X+8zXuptFEbXWuOYc+/Q2TtjsKQ17VaKnGpjScT
iIsPJkZxQ4wZsnqsM55ec9ZZZwKBgQC/rxlm41zFlOq8GSkNHBR3SWonLwduvLE2
24/0vI6NGkSJ/9AhBKn2gvloaVKSYBpi9B4MY/s/KHS3KtF/GrXLhURkHANBPoIY
faJtR5fzD4vvJrmrCSD3zbGpI+TQBcgb3f2b3wGzR6d9CthGfZaV53CzvAUoG6JZ
VHFgcmpOMwKBgFJ3T5bWlExHIJ2fDjgQwNzCCm0pwp54nkAG5i4PFE6FL/5VDzsE
OGlBVWSIana2/tNQf5fVkPFNia38lpAGpq2wR+F8iuIUebNpDe8LreD+kMwI2w4I
03iBvZaquCuTdZNSoTzTCtrRhy3zpXD3dRNJuPWMhKkUO5wnYMUva+ZFAoGANPou
+hnCrTUAP2ZwyxfErEdVGGlOE5QBIplCSzDF8UeeQ8m4+zcvxlrilbHuSVhYUpsH
pwMHEKicwXcLGacHMa2ufkCjwaeGC0DF4JAV9e6JDVrVm+jU/MgT3xx1g+zlJpaP
HkJfVO5r4wpZRfo14U5q/rHrdu9USn4lK7PTn7MCgYBPpeoLef41HwDi+/V0khS0
yVh1sJWF/SdvIoX2BcqAk/lSHRljVMvA1C73jeZjKZ8YfIABGoU9IboxkLX8Bt95
Z0T7IjoX9sW6DjuywwuKqoOELaveqe4eTv+nSzYrSkZFmtXl3G5bIFN3MNmNNEyL
xjqeoj5YC7MGTJeM8pHuPg==
-----END PRIVATE KEY-----
)pem";

// kClientCertificate
constexpr char kClientCertificate[] = R"pem(-----BEGIN CERTIFICATE-----
MIICyzCCAbOgAwIBAgIUOQVFU6bl3tKTjUsC8Dz/Pp+yImswDQYJKoZIhvcNAQEL
BQAwFDESMBAGA1UEAwwJbG9jYWxob3N0MB4XDTI2MDEwMTAwMDAwMFoXDTM2MDEw
MTAwMDAwMFowGTEXMBUGA1UEAwwOY2xpZW50LmV4YW1wbGUwggEiMA0GCSqGSIb3
DQEBAQUAA4IBDwAwggEKAoIBAQDWExhyV6529/6MJyodQcOss62lV9yYGs768NY6
1IQvo6M3hw2nyCdQWuBJLY31yZKF/Adx129GhtIEQkvh06Y3Pzmi4JyJAQj6+Jnj
N6GnzkKM4TlyFhZuTEzQBPuyMSA4a7Q6WreGwj+9N8l2PVYvdbV93WR2DqBgSdYc
yOYYN1njTTTjcdVBlCR5JVWm6LnGQTfjRjM+5bWXoRlCpbPTYsEM1XsLjwSTwmhi
/ANMwOQsyCsqGWgWhrr2gaVrCu1rFaARu58Foqti6b2peCXZrzi2yCPNyE37dYVK
e29QjPl4B7YZyYQEnNbA50N1Z0kgBaYcgIn4t6ppFYPnOphjAgMBAAGjEDAOMAwG
A1UdEwEB/wQCMAAwDQYJKoZIhvcNAQELBQADggEBAAaCNW9zM7NzLAYVoURuCJwx
XXq7sdcDE5NhaEtPAXzxCO2hJpugG6I8Fc8CtcTfFZjz4dkyIOq9m4w12UJvHgsx
AxlHJPoBGQywvqQ7KLCdX35VURHeVHUUJHmd8F1cKFibS2cMjBdz+rSjqcnyVX90
/NssFWYoO7nxuSPwhjhoBv8E8id4nB7PBtCH/zqreIXWZYcB9P4a3Vw6dzrawI8D
AiksnPLFs3Zkx5tqhcH7gk0qOfiN5kyIQmbj8aufjMZg1QqYebTA4BrDDGu6xQRV
jS5X+0rXGMOIKQZ59rsXkkrUCT8rpyFf/5Z3fKt+iOKGWxtZKyx19cElZJn1lNA=
-----END CERTIFICATE-----
)pem";
constexpr char kClientKey[] = R"pem(-----BEGIN PRIVATE KEY-----
MIIEvgIBADANBgkqhkiG9w0BAQEFAASCBKgwggSkAgEAAoIBAQDWExhyV6529/6M
JyodQcOss62lV9yYGs768NY61IQvo6M3hw2nyCdQWuBJLY31yZKF/Adx129GhtIE
Qkvh06Y3Pzmi4JyJAQj6+JnjN6GnzkKM4TlyFhZuTEzQBPuyMSA4a7Q6WreGwj+9
N8l2PVYvdbV93WR2DqBgSdYcyOYYN1njTTTjcdVBlCR5JVWm6LnGQTfjRjM+5bWX
oRlCpbPTYsEM1XsLjwSTwmhi/ANMwOQsyCsqGWgWhrr2gaVrCu1rFaARu58Foqti
6b2peCXZrzi2yCPNyE37dYVKe29QjPl4B7YZyYQEnNbA50N1Z0kgBaYcgIn4t6pp
FYPnOphjAgMBAAECggEAEtaKvXxWYUHqfilvuc2Q0aPc569nI8iijSks8olcxn2g
yvqd94IT/5MeDu9GZ91Tzc/2iCYpAYZMrEysAi5BsrV9tdKl9u854i5To5yNVuE+
MJW2aRuYRriwWIZC73sGNrpqzJwxPHES8p/NoS0j/+vDGFV0PGiGF8l3lE0Tfm7h
szEjG3a+B28M2noqHt6Fo3fGUPp2vTvdx7TXwycrjIYGANldEWFpjWnDHeYz5VwT
bC06WUso5XSO5lYDi6XlQcyGGHjF5+qROqWI6Ln2Lf1Ll1i+rK+RrXw/Gl55OoBs
NpPChasAJk7D+Fk1ucGNPbTnmWkbTbqaZ7mVBuq55QKBgQDr03MmFOgeMyAIdL5w
hL6Qq3q9aYfKparjCE+HAFAUK8VrwOwS7vnLm5sUwsNZeyb5JevrgrOvXxfwZ4bP
E0YTTGElb7OsWjRRZKPWOgor8wDyDThw7tatcQ8OzsSfSJ6Zka8j4JesQrTSBCpw
SGXdfvtf37jZ8DyYvigq0RmkpwKBgQDoY0tAbhXzj4tTahNoLedkxO8Rr9MdmQef
bbOHC+S6J9uUaBikG1qryEGnI1Izc2YLhtDhGlJtABQeS6mGZg0/PEzsJ8md6rSS
9mCzHEIDJ3JNStUA4mwNGQTYjGEJ2GMxw/sL5z7tmMmV/Run5JSM4PohKrjWsMi6
MkxyPNoZ5QKBgQCWz5+o79/NSFao8bfEDzArJm6U6QL9FlslW3A4XnvXmnJjSXnv
VcKLchSH/1GcTMSMurKX5vrwIPkXNa2hiarbtpG9tiSKCRnCH4EjA/TzTDEDmm7I
0gSZ4F6H0rUtQ+yhOuhtIjj84Z/vWtik+7ehIY6yLklxnk+yQpE/aH9kqwKBgQC9
EUwAN5CUgI0SaJMxh2djjPYUpcBVrFOPWmldzkdhTVxQ+gBSRA8ZA+ymVw5h3dmA
N0dqXUgCdrXnkBd0yUKt2BmdaSGX4YTYrKswDiWG+2j7iY6TEaRnY5uVs2Cf6fWK
X7C4loOUO2KHLU564nYZyFC4+1E3Gs2074dSyj+IIQKBgGf2/bvt8tg0RwkLfw4u
2Eixk8fr80YEVZqzahgZG4aZBYIVr+cIVr6Sy92WaroNWFQp0v5NKV6dKFxpSttp
6vLY+GSaJT7t7tagCWZkKDME8eHor8rkyvcre4yCqAvzurAnXZi9V7GtNbyJbAhK
pKSDcRMwBLTUEQ3dBLbearxt
-----END PRIVATE KEY-----
)pem";

// The same shape as CertificateFiles, for the cases that need a chain the fixture above does
// not hold: each case hands a different pair to the server, and one process has only one
// CertificateFiles.
class PemFiles {
public:
    PemFiles(std::string_view stem, const char* certificate, const char* key)
        : stem_(std::string(stem) + "-" + std::to_string(tinyrpc::test::process_id())) {
        certificate_path_ = stem_ + "-cert.pem";
        key_path_ = stem_ + "-key.pem";
        ok_ = write(certificate_path_, certificate) && write(key_path_, key);
    }

    ~PemFiles() {
        std::remove(certificate_path_.c_str());
        std::remove(key_path_.c_str());
    }

    PemFiles(const PemFiles&) = delete;
    PemFiles& operator=(const PemFiles&) = delete;

    bool ok() const noexcept { return ok_; }
    const std::string& certificate() const noexcept { return certificate_path_; }
    const std::string& key() const noexcept { return key_path_; }

    // The trust anchors are written too: for a self signed pair the certificate is its own
    // anchor, which is what makes "trusted chain, wrong name" separable from "untrusted".
    const std::string& anchors() const noexcept { return certificate_path_; }

private:
    static bool write(const std::string& path, const char* text) {
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        if (!file) {
            return false;
        }
        file << text;
        return file.good();
    }

    std::string stem_;
    std::string certificate_path_;
    std::string key_path_;
    bool ok_ = false;
};

}  // namespace tinyrpc::test

#endif  // TINYRPC_TEST_TLS_FIXTURE_HPP
