#ifndef TINYRPC_NET_TLS_ALPN_HPP
#define TINYRPC_NET_TLS_ALPN_HPP

#include <cstdint>
#include <string>
#include <string_view>

#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/metrics/registry.hpp"

namespace tinyrpc::tls {

// The one application protocol this tree speaks over TLS. Kept here rather than in the HTTP
// layer because both ends of the record layer need it: the client that must not send a preface
// over a protocol it did not agree on, and the server that must not parse frames on one.
inline constexpr std::string_view ALPN_H2 = "h2";

// Whether a negotiated protocol permits HTTP/2.
//
// An empty answer means nothing was negotiated: plaintext h2c (prior knowledge) or a TLS peer
// that named no ALPN. Both are allowed, because refusing them would break every h2c connection
// this tree serves; a deployment that wants "ALPN required" is a policy this constant
// deliberately does not encode, and it is not what the rejection below is about.
inline bool alpn_permits_h2(std::string_view negotiated) noexcept {
    return negotiated.empty() || negotiated == ALPN_H2;
}

// Which end refused, so one series can serve a deployment that runs both.
enum class AlpnRole : std::uint8_t { Client, Server };

inline const char* alpn_role_name(AlpnRole role) noexcept {
    return role == AlpnRole::Client ? "client" : "server";
}

// What a refused handshake leaves behind: one line and one count. Both are here rather than at
// the two call sites because the two ends must agree on the name and the labels -- an operator
// asking "is that port misconfigured" should not have to know which side asked.
//
// A rejection is rare by construction (a peer named a protocol this endpoint does not speak),
// so the counter needs no interval gate, and the line is written once per connection rather
// than once per byte.
inline void note_alpn_rejection(metrics::Registry* registry, AlpnRole role,
                                std::string_view negotiated) {
    TINYRPC_LOG_WARN("%s refuses an HTTP/2 connection: the handshake settled on ALPN %s",
                     alpn_role_name(role), std::string(negotiated).c_str());
    if (registry == nullptr) {
        return;
    }
    const Expected<metrics::Registry::Series*> series = registry->series(
        "tinyrpc_tls_alpn_rejections_total",
        "TLS handshakes whose negotiated ALPN this endpoint does not speak",
        metrics::Registry::Type::Counter,
        metrics::Registry::Labels{{"side", alpn_role_name(role)}, {"protocol", negotiated}});
    if (series) {
        series.value()->add(1);
    }
}

}  // namespace tinyrpc::tls

#endif  // TINYRPC_NET_TLS_ALPN_HPP
