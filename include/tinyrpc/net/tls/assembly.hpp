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
#include "tinyrpc/net/tls/registry.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/net/tls/tls_options.hpp"
#include "tinyrpc/net/tls/tls_transport.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc::tls {

class Assembly;

// The two entry points, declared before the class so `Assembly` can name them as friends and
// keep its constructor private: an assembly whose `enabled()` is true always carries a
// context, and that invariant is worth the two extra declarations.
inline Expected<Assembly> make_assembly(const TlsSettings& settings);
inline Expected<Assembly> make_assembly(const config::IniDocument& document,
                                        std::string_view section = keys::SECTION);

// One parked [tls] section, ready to serve.
//
// `TlsSettings` says what the configuration asks for, `Context` is the engine for it, and the
// two are useless apart: every surface that carries TLS wants the pair, and every surface
// that carries it today asks the caller for a different seam (`transport_factory` for the
// servers, an extra constructor argument for `HttpClient`, `use_tls()` for HTTP/2,
// `set_transport_factory()` for a channel). This is the pair, under one name, so a process can
// go from "here is the document" to "here is a server" without learning all four.
//
// Ownership is the point, not the convenience. A `Context` must outlive every session it
// produced, and the sessions live inside connections that outlive the local variable a caller
// assembled them from. So `Assembly` holds the context in a `shared_ptr` and hands out copies:
// the factory `server_factory()` returns owns a reference, and a context therefore cannot be
// destroyed while a transport built from it is still running. Nothing raw escapes.
//
// Disabled is a value, not a null pointer. A section with `enabled = false` -- or a document
// with no section at all -- yields an `Assembly` whose `enabled()` is false, whose `context()`
// is null and whose factory is empty. Callers keep their plaintext path, and there is no state
// in which "TLS was configured off" and "TLS failed to resolve" look alike.
class Assembly {
public:
    // Disabled, unconfigured: what a process that never saw a `[tls]` section holds.
    Assembly() = default;

    Assembly(const Assembly&) = default;
    Assembly(Assembly&&) noexcept = default;
    Assembly& operator=(const Assembly&) = default;
    Assembly& operator=(Assembly&&) noexcept = default;
    ~Assembly() = default;

    // Whether the listener or the dial this configuration feeds speaks TLS. False means the
    // plaintext path, with an empty factory and no context.
    bool enabled() const noexcept { return settings_.enabled; }

    Role role() const noexcept { return settings_.options.role; }

    const TlsSettings& settings() const noexcept { return settings_; }

    // The engine, shared with every transport built from this assembly. Null when disabled.
    std::shared_ptr<Context> context() const noexcept { return context_; }

    // The accepted-side factory `ConnectionManager::Options::transport_factory` expects. Empty
    // when disabled, so assigning it unconditionally cannot turn a plaintext listener into a
    // broken one.
    std::function<std::unique_ptr<Transport>(FdGuard)> server_factory() const {
        if (context_ == nullptr) {
            return {};
        }
        return make_transport_factory(context_);
    }

    // One line for the startup log, the same sentence `describe(TlsSettings)` prints.
    std::string describe() const { return tinyrpc::tls::describe(settings_); }

private:
    friend Expected<Assembly> make_assembly(const TlsSettings& settings);
    friend Expected<Assembly> make_assembly(const config::IniDocument& document,
                                            std::string_view section);

    Assembly(TlsSettings settings, std::shared_ptr<Context> context)
        : settings_(std::move(settings)), context_(std::move(context)) {}

    TlsSettings settings_{};
    std::shared_ptr<Context> context_;
};

// Resolves a configuration that has already been parsed. A disabled configuration is a valid
// assembly, not an error: "we do not serve TLS here" is a deployment decision, and refusing it
// would make it impossible to write one startup path for both modes.
//
// An enabled configuration this binary cannot honour is an error, never a downgrade. The two
// ways that happens are told apart in the log, because they have different fixes: a provider
// the binary does not carry (build/link problem, the carried list is printed) and a
// configuration the provider refuses (`#150`'s hostname gate, an unreadable certificate, a
// version the provider cannot reach).
inline Expected<Assembly> make_assembly(const TlsSettings& settings) {
    if (!settings.enabled) {
        return Assembly(settings, nullptr);
    }
    auto context = make_context(settings);
    if (!context) {
        if (context.error() == ErrorCode::NOT_SUPPORTED) {
            std::string carried;
            for (std::string_view name : available_providers()) {
                if (!carried.empty()) {
                    carried += ", ";
                }
                carried += name;
            }
            TINYRPC_LOG_ERROR(
                "[tls] provider '%s' is not in this binary (carried: %s); refusing to start "
                "without the encryption the configuration asked for",
                settings.provider.c_str(), carried.empty() ? "none" : carried.c_str());
        } else {
            const std::string_view reason = to_string(context.error());
            TINYRPC_LOG_ERROR("[tls] provider '%s' refused the [tls] configuration: %.*s",
                              settings.provider.c_str(), static_cast<int>(reason.size()),
                              reason.data());
        }
        return context.error();
    }
    return Assembly(settings, context.value());
}

// The whole path a startup reads: INI document in, assembly out. The section name is a
// parameter so a process with two listeners can keep two configurations apart, and it is
// carried into the error log, because "which section" is the first question a failed startup
// raises.
inline Expected<Assembly> make_assembly(const config::IniDocument& document,
                                        std::string_view section) {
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

}  // namespace tinyrpc::tls

#endif  // TINYRPC_NET_TLS_ASSEMBLY_HPP
