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
    static Endpoint accept() noexcept { return Endpoint(Side::Accept, {}, 0); }

    // A connection we dial. `host` is borrowed from the request target and read only during
    // `resolve_tls`, so it does not have to outlive the call. `port` is part of the peer: a
    // session belongs to one server, and the same address on another port is another server.
    static Endpoint connect(std::string_view host, std::uint16_t port = 0) noexcept {
        return Endpoint(Side::Connect, host, port);
    }

    bool is_accept() const noexcept { return side_ == Side::Accept; }
    std::string_view host() const noexcept { return host_; }
    std::uint16_t port() const noexcept { return port_; }

private:
    enum class Side { Accept, Connect };

    Endpoint(Side side, std::string_view host, std::uint16_t port) noexcept
        : side_(side), host_(host), port_(port) {}

    Side side_;
    std::string_view host_;
    std::uint16_t port_ = 0;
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
// The two address sets the association check needs, when the caller already resolved them.
//
// A synchronous dialer lets `resolve_tls` resolve both names itself (see `dial_reaches`). An
// event-loop client cannot: resolution is a blocking call and the loop thread never makes one. So
// the check is split into its facts and its rule -- the client resolves the dialed host and the
// configured peer name off the loop and hands the two answers here, and the rule (a common
// address means "the same peer") still lives in exactly one place.
struct Association {
    // What the dialed host resolved to.
    ::tinyrpc::EndpointSet dialed;
    // What the configuration's server_name resolved to.
    ::tinyrpc::EndpointSet named;
};

// Whether two address sets name the same peer: they share at least one address.
inline bool shares_address(const ::tinyrpc::EndpointSet& one, const ::tinyrpc::EndpointSet& other) {
    for (const ::tinyrpc::Endpoint& left : one) {
        for (const ::tinyrpc::Endpoint& right : other) {
            if (left.address == right.address) {
                return true;
            }
        }
    }
    return false;
}

// Which name a dial with this snapshot must have resolved besides what it dials, or empty when
// the association check has nothing to compare. True of a client configuration whose server_name
// is set and differs from what is dialed -- the case `resolve_tls` decides by resolving both
// names, unless the caller supplies the answers through an `Association`.
//
// The returned view is borrowed from `snapshot`, which the caller already owns.
inline std::string_view association_name(const Snapshot& snapshot, Endpoint endpoint) {
    if (endpoint.is_accept() || snapshot.context == nullptr) {
        return {};
    }
    const std::string& name = snapshot.settings.options.server_name;
    if (name.empty() || std::string_view(name) == endpoint.host()) {
        return {};
    }
    return name;
}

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
    return shares_address(dialed.value(), named.value());
}

// What a dial files its material under: the address and port it reaches, the name it presents,
// and the protocols it offers, all read from the same two places the handshake itself reads them
// -- the endpoint and the resolved options -- so the key cannot drift from the connection it
// describes.
inline PeerKey peer_key(const Endpoint& endpoint, const Options& options) {
    PeerKey key;
    key.host = std::string(endpoint.host());
    key.port = endpoint.port();
    key.server_name = options.server_name;
    for (const std::string& name : options.alpn) {
        if (!key.alpn_offer.empty()) {
            key.alpn_offer.push_back(',');
        }
        key.alpn_offer += name;
    }
    return key;
}

// The three refusals come before a provider is asked for anything, and each names what the
// operator has to change. They are errors rather than handshake failures because all three are
// configuration bugs that a first connection would otherwise surface as an unexplained alert.
//
// `known` is the association check's answer when the caller already resolved both names -- what
// an event-loop client does, so that this function makes no blocking call on the loop's thread.
// With `known == nullptr` the check resolves for itself, which is what every synchronous caller
// has always done. `snapshot` null reads as "nothing configured", the same as a disabled assembly.
inline Expected<std::shared_ptr<const Factory>> resolve_tls(
    const std::shared_ptr<const Snapshot>& snapshot, Custom custom, Endpoint endpoint,
    const Association* known = nullptr, const std::shared_ptr<SessionStore>& store = nullptr) {
    const bool configured = snapshot != nullptr && snapshot->context != nullptr;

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
        std::string_view(options.server_name) != endpoint.host()) {
        const bool reaches = known != nullptr
                                 ? shares_address(known->dialed, known->named)
                                 : dial_reaches(std::string(endpoint.host()), options.server_name);
        if (!reaches) {
            const std::string dialed(endpoint.host());
            TINYRPC_LOG_ERROR(
                "[tls] dialing '%s' with a configuration built for '%s': the address does not "
                "belong to that name, so this assembly cannot serve that peer",
                dialed.c_str(), options.server_name.c_str());
            return ErrorCode::INVALID_ARGUMENT;
        }
    }

    // A dial files its material per peer, so the factory a client gets is built here, once per
    // connection, closing over that peer's key: the assembly's own factory is one object for
    // every dial and knows nothing about who is being reached. One shared_ptr per connect is
    // the whole cost, next to a handshake that is orders of magnitude larger.
    //
    // Only a context that reports session_reuse reaches this path. A backend that cannot tell a
    // resumed handshake from a full one keeps the plain factory, so nothing about a capability
    // this process does not have is exercised on the connect path.
    if (!endpoint.is_accept() && snapshot->context->capabilities().session_reuse &&
        store != nullptr) {
        {
            const PeerKey key = peer_key(endpoint, options);
            const std::shared_ptr<Context> context = snapshot->context;
            return std::make_shared<const Factory>(
                [context, store, key](FdGuard socket) -> std::unique_ptr<Transport> {
                    std::string material = store->take(key);
                    std::unique_ptr<Session> session = context->create(std::move(socket));
                    if (session == nullptr) {
                        return nullptr;
                    }
                    if (!material.empty()) {
                        // A refusal is not an error: material from another version, or one the
                        // server's rotated key no longer covers, leaves the handshake to run in
                        // full, which is what a connection without material would have done.
                        (void)session->offer_session(material);
                    }
                    return std::make_unique<TlsTransport>(
                        std::move(session),
                        [store, key](Session& finished) {
                            store->note_handshake(finished.resumed());
                            std::string produced = finished.export_session();
                            if (!produced.empty()) {
                                store->put(key, std::move(produced));
                            }
                        },
                        [store, key](Session& finished) {
                            // What the close adds is material that only exists after the
                            // handshake finished: a TLS 1.3 ticket arrives with the first
                            // post-handshake flight, not with the Finished message. It replaces
                            // what the handshake stored, because it is the same peer's newer
                            // session.
                            std::string produced = finished.export_session();
                            if (!produced.empty()) {
                                store->put(key, std::move(produced));
                            }
                        });
                });
        }
    }

    return snapshot->factory;
}

// The assembly-shaped entry point every surface already calls: one atomic snapshot, then the
// function above. Kept as a separate overload so those call sites do not change.
inline Expected<std::shared_ptr<const Factory>> resolve_tls(const Assembly& assembly, Custom custom,
                                                            Endpoint endpoint) {
    return resolve_tls(assembly.snapshot(), std::move(custom), endpoint, nullptr,
                       assembly.client_store());
}

}  // namespace tinyrpc::tls

#endif  // TINYRPC_NET_TLS_RESOLVE_HPP
