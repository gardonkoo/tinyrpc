#ifndef TINYRPC_NET_TLS_RESOLVE_HPP
#define TINYRPC_NET_TLS_RESOLVE_HPP

#include <memory>
#include <string>
#include <string_view>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/net/tls/tls_transport.hpp"

namespace tinyrpc::tls {

// Which end of a connection a configuration is being resolved for, and -- for a dial -- the name
// this connection claims to be reaching.
//
// One value rather than two functions, because the number of surfaces that resolve TLS is about to
// be eight: a single signature is what keeps them from drifting into eight slightly different
// questions. The constructors are the vocabulary: a reader says `Endpoint::accept()` or
// `Endpoint::connect(host)` and the rest is checked for them.
class Endpoint {
public:
    // An accepted connection: the side that presents the certificate.
    static Endpoint accept() noexcept { return Endpoint(Side::Accept, {}); }

    // A connection we dial. `host` is borrowed from the request target and read only during
    // `resolve_tls`, so it does not have to outlive the call.
    static Endpoint connect(std::string_view host) noexcept { return Endpoint(Side::Connect, host); }

    bool is_accept() const noexcept { return side_ == Side::Accept; }
    std::string_view host() const noexcept { return host_; }

private:
    enum class Side { Accept, Connect };

    Endpoint(Side side, std::string_view host) noexcept : side_(side), host_(host) {}

    Side side_;
    std::string_view host_;
};

// The one place a configuration becomes something a connection can actually use.
//
// Every surface asks this, and asks it the same way: here is the assembly I was configured with,
// here is the context I still accept directly, here is which end I am. Before this entry point each
// of the eight answered a different question -- three ignored `enabled` entirely, two took a bare
// `Context`, none could be reloaded -- and that divergence is what let `[tls] enabled = true` mean
// plaintext on a live server.
//
// `custom` is a *wiring-time* seam and is meant to be empty on a per-connection call. It exists
// because two surfaces still accept a raw `shared_ptr<Context>` in their constructors; both sources
// at once is refused rather than silently preferring one, because that combination is precisely
// how the bare-context path came to override the section.
//
// Returns the factory to install, or null for "plaintext, take the ordinary path". Returning a
// value instead of filling in an options block is what keeps a reload reachable: the caller asks
// per connection, so the next connection sees the newest snapshot.
//
// The three refusals come before a provider is asked for anything, and each names what the operator
// has to change. They are errors rather than handshake failures because both of them are
// configuration bugs that a first connection would otherwise surface as an unexplained alert.
inline Expected<std::shared_ptr<const Factory>> resolve_tls(const Assembly& assembly,
                                                            const std::shared_ptr<Context>& custom,
                                                            Endpoint endpoint) {
    const std::shared_ptr<const Snapshot> snapshot = assembly.snapshot();
    const bool configured = snapshot->context != nullptr;

    if (configured && custom != nullptr) {
        const std::string shown = describe(snapshot->settings);
        TINYRPC_LOG_ERROR(
            "[tls] both a [tls] section (%s) and a context passed directly: refusing to guess "
            "which governs this connection; drop one",
            shown.c_str());
        return ErrorCode::INVALID_ARGUMENT;
    }

    if (!configured) {
        if (custom == nullptr) {
            return std::shared_ptr<const Factory>{};  // plaintext, and that is not an error
        }
        // The legacy seam, resolved where a caller still uses it: one factory per surface, built
        // once at wiring time. It cannot be reloaded, which is consistent -- an assembly that is
        // off has nothing to reload into (see `Assembly::reload`).
        return std::make_shared<const Factory>(make_transport_factory(custom));
    }

    const Options& options = snapshot->settings.options;
    if (endpoint.is_accept() != (options.role == Role::Server)) {
        const std::string shown = describe(snapshot->settings);
        TINYRPC_LOG_ERROR(
            "[tls] a %s is wired with %s: the two roles disagree, so every connection would fail "
            "the role check; fix the wiring or the section",
            endpoint.is_accept() ? "listener" : "client", shown.c_str());
        return ErrorCode::INVALID_ARGUMENT;
    }

    // ALPN and SNI are baked into the context when it is created, so an assembly serves exactly one
    // peer name. Dialing another one is a configuration bug, and catching it here names the two
    // names instead of leaving an operator with a verification failure after the handshake. A
    // configuration that configured no name promised nothing, so anything may be dialed.
    if (!endpoint.is_accept() && !options.server_name.empty() &&
        endpoint.host() != options.server_name) {
        const std::string dialed(endpoint.host());
        TINYRPC_LOG_ERROR(
            "[tls] dialing '%s' with a configuration built for '%s': the name is bound to the "
            "engine at creation, so this assembly cannot serve that peer",
            dialed.c_str(), options.server_name.c_str());
        return ErrorCode::INVALID_ARGUMENT;
    }

    return snapshot->factory;
}

}  // namespace tinyrpc::tls

#endif  // TINYRPC_NET_TLS_RESOLVE_HPP
