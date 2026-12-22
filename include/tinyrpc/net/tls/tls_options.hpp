#ifndef TINYRPC_NET_TLS_TLS_OPTIONS_HPP
#define TINYRPC_NET_TLS_TLS_OPTIONS_HPP

#include <chrono>
#include <string>
#include <vector>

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
    // How often a running process re-reads the chain, the key and the trust anchors. Zero, the
    // default, means "never": rotation stays a deliberate act -- an admin call or a restart --
    // until a deployment asks for the timer. It sits here rather than in `Options` because it is
    // a policy about the material, not a parameter of the engine.
    std::chrono::seconds reload_interval{0};
    Options options;
};

// One line for the startup log, so "is it on, and with what" is answered by the process
// itself rather than by reading the deployment's files later.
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
    // Named rather than implied: "chain checked, name not" is a decision the startup log has
    // to show, because it is the one an operator will otherwise discover from an incident.
    if (!settings.options.verify_hostname) {
        text += ",chain-only";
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
