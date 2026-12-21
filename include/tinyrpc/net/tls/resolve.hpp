#ifndef TINYRPC_NET_TLS_RESOLVE_HPP
#define TINYRPC_NET_TLS_RESOLVE_HPP

#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/resolver.hpp"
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
    static Endpoint connect(std::string_view host) noexcept {
        return Endpoint(Side::Connect, host);
    }

    bool is_accept() const noexcept { return side_ == Side::Accept; }
    std::string_view host() const noexcept { return host_; }

private:
    enum class Side { Accept, Connect };

    Endpoint(Side side, std::string_view host) noexcept : side_(side), host_(host) {}

    Side side_;
    std::string_view host_;
};

// A record layer a surface was handed directly, if it still accepts one.
//
// Two shapes exist because two generations of the API do: `admin_server` and the clients took a
// `Context`, every server took a ready `transport_factory`. Naming both here is what lets one
// function decide which source governs instead of each surface deciding for itself -- and it is
// what keeps `make_transport_factory` at one call site per side rather than one per surface.
//
// A `Custom` is built where the surface is *wired*, not per connection: a server wraps its
// `transport_factory` once in `prepare()`, so an accept path still costs one reference copy.
class Custom {
public:
    // Nothing handed over: the assembly alone decides.
    Custom() noexcept = default;

    // A context the caller built. Wrapped here rather than at the call site so the wrapping has
    // exactly one home; a null context is "nothing handed over" rather than a factory that would
    // dereference it on the first connection.
    static Custom from_context(std::shared_ptr<Context> context) {
        Custom custom;
        if (context != nullptr) {
            custom.factory_ =
                std::make_shared<const Factory>(make_transport_factory(std::move(context)));
        }
        return custom;
    }

    // A factory already built by the caller -- a server's `transport_factory`.
    static Custom from_factory(std::shared_ptr<const Factory> factory) {
        Custom custom;
        custom.factory_ = std::move(factory);
        return custom;
    }

    bool given() const noexcept { return factory_ != nullptr; }

    const std::shared_ptr<const Factory>& factory() const noexcept { return factory_; }

private:
    std::shared_ptr<const Factory> factory_;
};

// The one place a configuration becomes something a connection can actually use.
//
// Every surface asks this, and asks it the same way: here is the assembly I was configured with,
// here is the record layer I was handed directly, here is which end I am. Before this entry point
// each of the eight answered a different question -- three ignored `enabled` entirely, two took a
// bare `Context`, none could be reloaded -- and that divergence is what let `[tls] enabled = true`
// mean plaintext on a live server.
//
// `custom` is a *wiring-time* seam. Handing it together with a configured section is refused
// rather than resolved, because "prefer the section" is the silent override this function exists
// to kill. That also keeps the two consistent: an assembly that is off has nothing to reload into,
// so a caller-built record layer can never be stale.
//
// Returns the factory to install, or null for "plaintext, take the ordinary path". Returning a
// value instead of filling in an options block is what keeps a reload reachable: the caller asks
// per connection, so the next connection sees the newest snapshot.
//
// Whether dialing `host` can be reaching the peer this configuration names.
//
// "The strings match" is too strict to be right: a certificate names a peer, and reaching that peer
// by its address is the same peer. So the two are associated through the framework's own resolver
// -- an address answers with itself, a name with the addresses it has -- and the dial is allowed
// when the two answer with a common address. Nothing here is a trust decision: the engine still
// verifies the certificate against `server_name` whatever was dialed.
//
// A name that does not resolve is refused rather than allowed. "Could not tell" is the one answer
// that would let a mis-wired assembly dial a stranger, which is the whole reason this check exists.
//
// The port only keys the lookup; no connection is made with it.
inline bool dial_reaches(const std::string& host, const std::string& name) {
    if (host == name) {
        return true;  // the configuration named what it dials: nothing to associate
    }
    constexpr std::uint16_t kAssociationPort = 0;
    const Expected<::tinyrpc::EndpointSet> dialed = Resolver::resolve_once(host, kAssociationPort);
    if (!dialed) {
        TINYRPC_LOG_ERROR("[tls] cannot resolve the dialed host '%s': error %d", host.c_str(),
                          static_cast<int>(dialed.error()));
        return false;
    }
    const Expected<::tinyrpc::EndpointSet> named = Resolver::resolve_once(name, kAssociationPort);
    if (!named) {
        TINYRPC_LOG_ERROR("[tls] cannot resolve the configured peer name '%s': error %d",
                          name.c_str(), static_cast<int>(named.error()));
        return false;
    }
    for (const ::tinyrpc::Endpoint& one : dialed.value()) {
        for (const ::tinyrpc::Endpoint& other : named.value()) {
            if (one.address == other.address) {
                return true;
            }
        }
    }
    return false;
}

// The three refusals come before a provider is asked for anything, and each names what the
// operator has to change. They are errors rather than handshake failures because all three are
// configuration bugs that a first connection would otherwise surface as an unexplained alert.
inline Expected<std::shared_ptr<const Factory>> resolve_tls(const Assembly& assembly, Custom custom,
                                                            Endpoint endpoint) {
    const std::shared_ptr<const Snapshot> snapshot = assembly.snapshot();
    const bool configured = snapshot->context != nullptr;

    if (configured && custom.given()) {
        const std::string shown = describe(snapshot->settings);
        TINYRPC_LOG_ERROR(
            "[tls] both a [tls] section (%s) and a record layer passed directly: refusing to guess "
            "which governs this connection; drop one",
            shown.c_str());
        return ErrorCode::INVALID_ARGUMENT;
    }

    if (!configured) {
        return custom.factory();  // null when nothing was handed over: plaintext, not an error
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
        !dial_reaches(std::string(endpoint.host()), options.server_name)) {
        const std::string dialed(endpoint.host());
        TINYRPC_LOG_ERROR(
            "[tls] dialing '%s' with a configuration built for '%s': the address does not belong "
            "to "
            "that name, so this assembly cannot serve that peer",
            dialed.c_str(), options.server_name.c_str());
        return ErrorCode::INVALID_ARGUMENT;
    }

    return snapshot->factory;
}

}  // namespace tinyrpc::tls

#endif  // TINYRPC_NET_TLS_RESOLVE_HPP
