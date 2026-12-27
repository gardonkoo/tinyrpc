#ifndef TINYRPC_NET_TLS_ASSEMBLY_HPP
#define TINYRPC_NET_TLS_ASSEMBLY_HPP

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "tinyrpc/config/ini.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/tls/config.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/net/tls/registry.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/net/tls/tls_options.hpp"
#include "tinyrpc/net/tls/tls_transport.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc::tls {

namespace detail {

// Turns a configuration into the one immutable value every connection reads.
//
// A disabled configuration is a valid snapshot, not an error: "we do not serve TLS here" is a
// deployment decision, and refusing it would make it impossible to write one startup path for
// both modes. It carries the settings it was built from so `describe()` still says what the
// operator wrote, and no context, which is what makes the handle read as plaintext.
//
// An enabled configuration this binary cannot honour is an error, never a downgrade. The two ways
// that happens are told apart in the log because they have different fixes: a provider this binary
// does not carry (build/link problem, the carried list is printed) and a configuration the provider
// refuses (`#150`'s hostname gate, an unreadable certificate, a version the provider cannot reach).
inline Expected<std::shared_ptr<const Snapshot>> make_snapshot(const TlsSettings& settings) {
    auto snapshot = std::make_shared<Snapshot>();
    snapshot->settings = settings;
    if (!settings.enabled) {
        return std::shared_ptr<const Snapshot>(std::move(snapshot));
    }
    auto context = make_context(settings);
    if (!context) {
        if (context.error() == ErrorCode::NOT_SUPPORTED) {
            std::string carried;
            bool present = false;
            for (std::string_view name : available_providers()) {
                present = present || name == settings.provider;
                if (!carried.empty()) {
                    carried += ", ";
                }
                carried += name;
            }
            if (present) {
                // Carried, but not with the part of the configuration it cannot honour -- a
                // deployment key, say. Saying "not in this binary" here would send the operator
                // looking at their build for a setting they are just not allowed to use.
                TINYRPC_LOG_ERROR(
                    "[tls] provider '%s' cannot honour the [tls] configuration in this build; "
                    "refusing to start without the encryption the configuration asked for",
                    settings.provider.c_str());
            } else {
                TINYRPC_LOG_ERROR(
                    "[tls] provider '%s' is not in this binary (carried: %s); refusing to start "
                    "without the encryption the configuration asked for",
                    settings.provider.c_str(), carried.empty() ? "none" : carried.c_str());
            }
        } else {
            const std::string_view reason = to_string(context.error());
            TINYRPC_LOG_ERROR("[tls] provider '%s' refused the [tls] configuration: %.*s",
                              settings.provider.c_str(), static_cast<int>(reason.size()),
                              reason.data());
        }
        return context.error();
    }
    snapshot->context = context.value();
    snapshot->factory = std::make_shared<const Factory>(make_transport_factory(snapshot->context));
    return std::shared_ptr<const Snapshot>(std::move(snapshot));
}

// An empty setting is a fact ("no trust anchor configured"), not a missing value: a log line
// that prints an empty field reads like a truncated one.
inline const char* path_or_none(const std::string& path) {
    return path.empty() ? "<none>" : path.c_str();
}

}  // namespace detail

// Resolves a configuration that has already been parsed.
//
// The work is `detail::make_snapshot`; this is the name the library exposes, because "assemble a
// [tls] section into something a process can serve with" is the sentence a caller writes.
inline Expected<Assembly> make_assembly(const TlsSettings& settings) {
    const auto snapshot = detail::make_snapshot(settings);
    if (!snapshot) {
        return snapshot.error();
    }
    return Assembly(snapshot.value());
}

// The whole path a startup reads: INI document in, assembly out. The section name is a parameter
// so a process with two listeners can keep two configurations apart, and it is carried into the
// error log, because "which section" is the first question a failed startup raises.
inline Expected<Assembly> make_assembly(const config::IniDocument& document,
                                        std::string_view section = keys::SECTION) {
    const auto settings = parse_tls_settings(document, section);
    if (!settings) {
        const std::string_view reason = to_string(settings.error());
        TINYRPC_LOG_ERROR("[tls] section '%.*s' did not resolve: %.*s",
                          static_cast<int>(section.size()), section.data(),
                          static_cast<int>(reason.size()), reason.data());
        return settings.error();
    }
    return make_assembly(settings.value());
}

// Defined here rather than in `handle.hpp` because resolving a configuration needs the provider
// registry, and every server header carries a handle without wanting that include.
//
// The three refusals come first, before a provider is asked to build anything: a reload that
// changes what this assembly *is* (on/off, provider, side) is not a reload, and performing it would
// leave the process in a state no configuration file describes -- encryption on old connections and
// off on new ones, or a startup line naming a provider that is no longer running.
inline Expected<void> Assembly::reload(const TlsSettings& next) {
    if (state_ == nullptr) {
        return ErrorCode::INVALID_ARGUMENT;  // moved from; there is no state to publish into
    }
    const std::shared_ptr<const Snapshot> current = snapshot();
    const TlsSettings& live = current->settings;
    if (next.enabled != live.enabled || next.provider != live.provider ||
        next.options.role != live.options.role) {
        TINYRPC_LOG_ERROR(
            "[tls] a reload cannot change enabled, provider or role (live: %s); restart instead",
            tinyrpc::tls::describe(live).c_str());
        return ErrorCode::INVALID_ARGUMENT;
    }
    const auto built = detail::make_snapshot(next);
    if (!built) {
        return built.error();
    }
    // A reference, not a copy: atomic_store takes the value it publishes, and copying here first
    // would only make a second one.
    const std::shared_ptr<const Snapshot>& published = built.value();
    std::atomic_store(&state_->current, published);
    // A reload that succeeded silently would leave operators reading the boot line forever.
    TINYRPC_LOG_INFO("[tls] reloaded: %s", tinyrpc::tls::describe(next).c_str());
    return {};
}

// What an interval tick, an operator's admin call and a rotation script all end up in: resolve what
// is live again, which re-reads the three files the configuration names. Written as a separate
// entry point rather than left to the caller because `reload(settings())` reads like a no-op, and a
// rotation path that looks like a no-op is one a reviewer will assume does nothing.
inline Expected<void> Assembly::reload_from_files() {
    if (state_ == nullptr) {
        return ErrorCode::INVALID_ARGUMENT;  // moved from; there is no state to publish into
    }
    const TlsSettings settings = snapshot()->settings;
    const Expected<void> result = reload(settings);
    // The provider logs which file refused it and why when a reload fails, but a successful one
    // used to say only "reloaded: tls=openssl(server,min=1.2)" -- no path. Three hours later
    // nobody can answer "which chain is this process actually reading", which is the first
    // question a rotation raises. Paths, never material: a PEM body in a log is a leaked key.
    if (result && settings.enabled) {
        TINYRPC_LOG_INFO("[tls] reloaded from certificate_chain=%s private_key=%s trusted_ca=%s",
                         detail::path_or_none(settings.options.certificate_chain),
                         detail::path_or_none(settings.options.private_key),
                         detail::path_or_none(settings.options.trusted_ca));
    }
    return result;
}

}  // namespace tinyrpc::tls

#endif  // TINYRPC_NET_TLS_ASSEMBLY_HPP
