#ifndef TINYRPC_NET_TLS_RESOLVE_HPP
#define TINYRPC_NET_TLS_RESOLVE_HPP

#include <memory>
#include <string>
#include <string_view>
#include <utility>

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
// True for something that addresses a peer by number rather than by name.
//
// Only the name check below asks, so this is a character test and not an address parser: an
// address literal can never match a certificate's name, and refusing one would break the
// deployment that reaches a named certificate through its IP -- the case `verify_hostname = false`
// exists to document. Requiring a dot or a colon keeps names such as `face` out of it.
inline bool is_numeric_host(std::string_view host) noexcept {
    if (host.find('.') == std::string_view::npos && host.find(':') == std::string_view::npos) {
        return false;
    }
    for (const char character : host) {
        const bool numeric = (character >= '0' && character <= '9') || character == '.' ||
                             character == ':' || character == '[' || character == ']' ||
                             (character >= 'a' && character <= 'f') ||
                             (character >= 'A' && character <= 'F');
        if (!numeric) {
            return false;
        }
    }
    return true;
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
        !is_numeric_host(endpoint.host()) && endpoint.host() != options.server_name) {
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
