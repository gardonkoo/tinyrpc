#ifndef TINYRPC_NET_TLS_TLS_OPTIONS_HPP
#define TINYRPC_NET_TLS_TLS_OPTIONS_HPP

#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/tls/tls.hpp"

namespace tinyrpc::tls {

// Runtime configuration of the record layer.
//
// The build decides which providers exist; this decides which one a process uses and with
// what material. Both are needed and neither substitutes for the other: a binary that
// carries two backends still has to be told which one to run, and a runtime that names a
// backend the build does not carry has to fail at startup rather than fall back to
// plaintext without anyone noticing.
//
// Resolution keeps its distance from the wire: `enabled` false means the listener is plain
// TCP and nothing is advertised, so there is no state where a process promises TLS on a
// port that answers cleartext.
struct TlsSettings {
    bool enabled = false;
    std::string provider = "openssl";
    Options options;
};

// Defaults, overridden by the environment. Reads:
//
//   TINYRPC_TLS                  on | off                     (default off)
//   TINYRPC_TLS_PROVIDER         a name from available_providers()  (default openssl)
//   TINYRPC_TLS_ROLE             server | client              (default server)
//   TINYRPC_TLS_CERT             PEM chain file               (server: required)
//   TINYRPC_TLS_KEY              PEM private key file         (server: required)
//   TINYRPC_TLS_CA               PEM trust anchors            (client: required when verifying)
//   TINYRPC_TLS_REQUIRE_CLIENT_CERT  on | off                  (server only, default off)
//   TINYRPC_TLS_VERIFY_PEER      on | off                     (client only, default on)
//   TINYRPC_TLS_MIN_VERSION      1.2 | 1.3                    (default 1.2)
//   TINYRPC_TLS_ALPN             comma separated protocol names (default empty)
//   TINYRPC_TLS_SERVER_NAME      SNI name                     (client only)
//
// Every value is checked here, where the error can name the variable, instead of at the
// first connection where it would look like a protocol failure. An unset variable keeps its
// default; a set but unparsable one is an error, never a silent fallback.
inline Expected<TlsSettings> tls_settings_from_environment() {
    TlsSettings settings;

    const auto read_flag = [](const char* name, bool& out) -> bool {
        const char* value = std::getenv(name);
        if (value == nullptr) {
            return true;
        }
        const std::string_view text(value);
        if (text == "on" || text == "1" || text == "true") {
            out = true;
            return true;
        }
        if (text == "off" || text == "0" || text == "false" || text.empty()) {
            out = false;
            return true;
        }
        return false;
    };

    if (!read_flag("TINYRPC_TLS", settings.enabled) ||
        !read_flag("TINYRPC_TLS_REQUIRE_CLIENT_CERT",
                   settings.options.require_client_certificate) ||
        !read_flag("TINYRPC_TLS_VERIFY_PEER", settings.options.verify_peer)) {
        return ErrorCode::CONFIG_PARSE_ERROR;
    }

    const auto read_string = [](const char* name, std::string& out) {
        const char* value = std::getenv(name);
        if (value != nullptr && *value != '\0') {
            out = value;
        }
    };
    read_string("TINYRPC_TLS_PROVIDER", settings.provider);
    read_string("TINYRPC_TLS_CERT", settings.options.certificate_chain);
    read_string("TINYRPC_TLS_KEY", settings.options.private_key);
    read_string("TINYRPC_TLS_CA", settings.options.trusted_ca);
    read_string("TINYRPC_TLS_SERVER_NAME", settings.options.server_name);

    if (const char* role = std::getenv("TINYRPC_TLS_ROLE"); role != nullptr && *role != '\0') {
        const std::string_view text(role);
        if (text == "server") {
            settings.options.role = Role::Server;
        } else if (text == "client") {
            settings.options.role = Role::Client;
        } else {
            return ErrorCode::CONFIG_PARSE_ERROR;
        }
    }

    if (const char* version = std::getenv("TINYRPC_TLS_MIN_VERSION");
        version != nullptr && *version != '\0') {
        const std::string_view text(version);
        if (text == "1.2") {
            settings.options.min_version = Version::Tls12;
        } else if (text == "1.3") {
            settings.options.min_version = Version::Tls13;
        } else {
            return ErrorCode::CONFIG_PARSE_ERROR;
        }
    }

    if (const char* alpn = std::getenv("TINYRPC_TLS_ALPN"); alpn != nullptr && *alpn != '\0') {
        std::string_view rest(alpn);
        while (!rest.empty()) {
            const std::size_t comma = rest.find(',');
            const std::string_view name = rest.substr(0, comma);
            if (name.empty()) {
                return ErrorCode::CONFIG_PARSE_ERROR;
            }
            settings.options.alpn.emplace_back(name);
            if (comma == std::string_view::npos) {
                break;
            }
            rest.remove_prefix(comma + 1);
        }
    }

    return settings;
}

// One line for the startup log, so "is it on, and with what" is answered by the process
// itself rather than by reading the deployment's environment later.
inline std::string describe(const TlsSettings& settings) {
    if (!settings.enabled) {
        return "tls=off";
    }
    std::string text = "tls=" + settings.provider;
    text += settings.options.role == Role::Server ? "(server" : "(client";
    text += settings.options.min_version == Version::Tls13 ? ",min=1.3" : ",min=1.2";
    if (settings.options.require_client_certificate) {
        text += ",client-cert";
    }
    if (!settings.options.alpn.empty()) {
        text += ",alpn=";
        for (std::size_t index = 0; index < settings.options.alpn.size(); ++index) {
            if (index != 0) {
                text += "+";
            }
            text += settings.options.alpn[index];
        }
    }
    text += ")";
    return text;
}

}  // namespace tinyrpc::tls

#endif  // TINYRPC_NET_TLS_TLS_OPTIONS_HPP
