#ifndef TINYRPC_NET_TLS_HANDLE_HPP
#define TINYRPC_NET_TLS_HANDLE_HPP

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/tls/session_store.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/net/tls/tls_options.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc::tls {

// The one shape every surface installs to turn a descriptor into an encrypted stream.
//
// Spelled out rather than repeated as `std::function<...>` at eight call sites so the type is
// greppable, and so `Snapshot` can name it without each of those eight paying for a second copy
// of the transport and socket includes.
using Factory = std::function<std::unique_ptr<Transport>(FdGuard)>;

// Everything one configuration resolve produces, frozen.
//
// Settings, engine and factory are published together or not at all, which is the whole reason
// this struct exists. Held apart, a reload would let a reader see the new `TlsSettings` beside the
// certificate of the previous generation and report a configuration no process ever ran. A
// published snapshot is immutable -- the compiler enforces that through `shared_ptr<const
// Snapshot>` at every read site.
//
// Build one through `make_snapshot()` in `assembly.hpp`, which is where a provider can be
// resolved. A snapshot assembled by hand is not an error, but it is not trusted to mean anything
// either: an assembly reads itself as enabled only when this carries a context, so a settings
// object saying `enabled = true` beside a null context degrades to plaintext instead of
// pretending to encrypt.
struct Snapshot {
    TlsSettings settings;
    std::shared_ptr<Context> context;
    // Prebuilt on purpose. An accept path that constructed this on every connection would
    // allocate on every handshake; one that cached the result outside the snapshot would stop
    // seeing a reload. Owning it here is what makes both properties true at the same time.
    std::shared_ptr<const Factory> factory;
};

// The only mutable node a reload touches. Held by `shared_ptr`, so every copy of an `Assembly` --
// one per server, one per client -- observes the same swap.
struct State {
    std::shared_ptr<const Snapshot> current;
    // Client side session material for every peer this assembly dials. It lives beside the
    // snapshot rather than inside one because a reload replaces the engine, not the peers: a
    // rotated certificate does not make the far end a different server, and the ticket key a
    // session was issued under belongs to that server. Copies of an assembly share this node,
    // so two components handed one configuration also share one store -- which is the point of
    // sharing a handle at all.
    std::shared_ptr<SessionStore> client_store = std::make_shared<SessionStore>();
};

// The snapshot a process that never configured TLS holds. One shared instance: it is immutable
// and there is nothing in it to tell two of them apart.
inline std::shared_ptr<const Snapshot> disabled_snapshot() {
    static const auto snapshot = std::make_shared<const Snapshot>(Snapshot{});
    return snapshot;
}

// One parked [tls] configuration, in the shape every surface expects.
//
// `TlsSettings` says what the configuration asks for, `Context` is the engine for it, and the
// pair is useless apart: every surface that carries TLS wants both, and before this handle each
// of them asked the caller for a different seam. This is the pair under one name.
//
// Copying is cheap and shares. An `Assembly` holds a `shared_ptr` to its `State`, so the same
// value handed to five servers and three clients is one configuration, and a reload through any
// one copy is seen by all of them. Callers that want two independent configurations call
// `make_assembly` twice -- two handles are two trust domains, two copies of one handle are one.
//
// Disabled is a value, not a null pointer: `enabled()` false, null `context()`, null `factory()`.
// A section with `enabled = false`, a document with no section at all, and a default constructed
// assembly all read that way, so callers keep their plaintext path and there is no state in which
// "configured off" and "failed to resolve" look alike.
//
// The constructor is public and takes a snapshot, so nothing here needs a friend: the invariant
// "enabled means encrypted" is derived from the context rather than asserted, and the only place
// that can produce a context is the provider registry behind `make_assembly`.
//
// `reload()` is declared here and defined in `assembly.hpp`: resolving a new configuration needs
// that registry, which this header deliberately does not pull in. Code that reloads includes
// `assembly.hpp`; code that only carries a handle includes this one.
class Assembly {
public:
    // Disabled, unconfigured: what a process that never saw a `[tls]` section holds.
    //
    // The state is allocated per instance rather than shared with every other default assembly,
    // because a reload would otherwise mutate one process wide node and change the meaning of an
    // unrelated server's default options.
    Assembly() : state_(std::make_shared<State>(State{disabled_snapshot()})) {}

    // Takes a resolved configuration. Public because the alternative is a friend declaration in a
    // header every server includes, and the invariant does not need one: see `enabled()`.
    explicit Assembly(std::shared_ptr<const Snapshot> snapshot)
        : state_(std::make_shared<State>(State{std::move(snapshot)})) {}

    Assembly(const Assembly&) = default;
    Assembly(Assembly&&) noexcept = default;
    Assembly& operator=(const Assembly&) = default;
    Assembly& operator=(Assembly&&) noexcept = default;
    ~Assembly() = default;

    // Whether the listener or the dial this configuration feeds speaks TLS.
    //
    // Read off the context rather than off `settings.enabled`, so "the configuration asked for
    // encryption" and "this handle can encrypt" can never disagree: a snapshot without a context
    // is plaintext no matter what its settings say.
    bool enabled() const noexcept { return snapshot()->context != nullptr; }

    Role role() const noexcept { return snapshot()->settings.options.role; }

    // A copy, not a reference: the live settings sit inside a snapshot a reload can replace at any
    // moment, and handing out a reference to it would be a dangling pointer waiting for the next
    // reload.
    TlsSettings settings() const { return snapshot()->settings; }

    // The engine, shared with every transport built from this assembly. Null when disabled.
    std::shared_ptr<Context> context() const { return snapshot()->context; }

    // One atomic read of everything a connection needs. Every other accessor goes through here, so
    // a caller reading two fields through two accessors can still land on either side of a reload;
    // a caller that keeps the snapshot cannot.
    std::shared_ptr<const Snapshot> snapshot() const {
        if (state_ == nullptr) {
            return disabled_snapshot();  // moved from; reads as disabled rather than crashing
        }
        return std::atomic_load(&state_->current);
    }

    // The factory as a shared, immutable value: taking it costs one reference, not one
    // `std::function` copy. Null when disabled.
    std::shared_ptr<const Factory> factory() const { return snapshot()->factory; }

    // Where this assembly files the session material its dials produce. Shared by every copy of
    // the handle, and kept across reloads. Null only for a moved-from assembly.
    std::shared_ptr<SessionStore> client_store() const {
        if (state_ == nullptr) {
            return nullptr;
        }
        return state_->client_store;
    }

    // One line for the startup log and for every successful reload, the same sentence
    // `describe(TlsSettings)` prints.
    std::string describe() const { return tinyrpc::tls::describe(snapshot()->settings); }

    // Replaces the configuration for every connection established after this returns. Existing
    // connections keep the engine they were built with, which is the only behaviour that does not
    // tear a live handshake in half.
    //
    // Not every change is a reload. `enabled`, `provider` and `role` are refused with
    // `INVALID_ARGUMENT`: flipping the first turns a live listener into "old connections
    // encrypted, new ones in the clear", the second makes the startup line describe a provider the
    // process no longer runs, and the third makes every later accept fail its role check. Those
    // three are a restart, and saying so is better than performing half of one.
    Expected<void> reload(const TlsSettings& next);

    // The same swap, driven by the files rather than by a settings object: the live configuration
    // is resolved again, which re-reads the certificate chain, the private key and the trust
    // anchors from disk. Rotation is therefore "call this", and the three identity changes
    // `reload()` refuses are refused here for the same reason -- the settings being re-read are the
    // ones already live, so a reload cannot smuggle in a new provider or side either.
    //
    // Declared beside `reload()` and defined in `assembly.hpp` because reading the files is the
    // provider's job and the provider registry lives there.
    Expected<void> reload_from_files();

private:
    std::shared_ptr<State> state_;
};

}  // namespace tinyrpc::tls

#endif  // TINYRPC_NET_TLS_HANDLE_HPP
