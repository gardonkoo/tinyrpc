#ifndef TINYRPC_NET_TLS_ALPN_HPP
#define TINYRPC_NET_TLS_ALPN_HPP

#include <string_view>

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

}  // namespace tinyrpc::tls

#endif  // TINYRPC_NET_TLS_ALPN_HPP
