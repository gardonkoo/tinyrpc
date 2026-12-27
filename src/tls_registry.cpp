#include "tinyrpc/net/tls/registry.hpp"

#include <memory>
#include <string_view>
#include <vector>

#include "tinyrpc/net/tls/internal/abi_adapter.hpp"
#include "tinyrpc/net/tls/internal/provider_abi.h"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/net/tls/tls_options.hpp"

namespace tinyrpc::tls {
namespace {

// The entry symbol every backend archive exports.
//
// Two declarations per backend, chosen by how the build linked it:
//
//   * TINYRPC_TLS_CARRIES_<NAME> is defined when this build compiled and linked that
//     archive. The reference is then strong, which is what makes the linker pull the object
//     out of the archive: a weak reference alone would leave the member unextracted and the
//     symbol null, so "both backends are available at run time" would silently degrade to
//     "whichever the linker happened to need".
//   * Without the definition the reference is weak, so a binary that linked only one
//     archive still resolves the other to null instead of failing to link.
//
// Either way the choice between the providers that are present is made at run time by name.
// MSVC has no weak symbol attribute: an absent provider is redirected to a local stub that
// returns null, which is equivalent to an unresolved weak reference on the GNU toolchain.
#if defined(TINYRPC_TLS_HAS_WEAK_SYMBOLS) && TINYRPC_TLS_HAS_WEAK_SYMBOLS
#if defined(TINYRPC_TLS_CARRIES_OPENSSL)
extern "C" const tinyrpc_tls_provider_v1* tinyrpc_tls_provider_openssl_v1(void);
#else
extern "C" const tinyrpc_tls_provider_v1* tinyrpc_tls_provider_openssl_v1(void)
    __attribute__((weak));
#endif

#if defined(TINYRPC_TLS_CARRIES_MBEDTLS)
extern "C" const tinyrpc_tls_provider_v1* tinyrpc_tls_provider_mbedtls_v1(void);
#else
extern "C" const tinyrpc_tls_provider_v1* tinyrpc_tls_provider_mbedtls_v1(void)
    __attribute__((weak));
#endif
#elif defined(_MSC_VER)
extern "C" const tinyrpc_tls_provider_v1* tinyrpc_tls_provider_openssl_v1(void);
extern "C" const tinyrpc_tls_provider_v1* tinyrpc_tls_provider_mbedtls_v1(void);

#if !defined(TINYRPC_TLS_CARRIES_OPENSSL)
extern "C" const tinyrpc_tls_provider_v1* tinyrpc_tls_provider_openssl_v1_stub(void) {
    return nullptr;
}
#pragma comment( \
    linker, "/alternatename:tinyrpc_tls_provider_openssl_v1=tinyrpc_tls_provider_openssl_v1_stub")
#endif

#if !defined(TINYRPC_TLS_CARRIES_MBEDTLS)
extern "C" const tinyrpc_tls_provider_v1* tinyrpc_tls_provider_mbedtls_v1_stub(void) {
    return nullptr;
}
#pragma comment( \
    linker, "/alternatename:tinyrpc_tls_provider_mbedtls_v1=tinyrpc_tls_provider_mbedtls_v1_stub")
#endif
#else
#error "TLS provider discovery requires GNU weak symbols or MSVC alternatename support"
#endif

using Entry = const tinyrpc_tls_provider_v1* (*)();

// The only place that knows backend names, and it holds symbols rather than headers: a
// build that links no TLS archive still compiles this file.
const std::vector<Entry>& weak_entries() {
    static const std::vector<Entry> entries{
        &tinyrpc_tls_provider_openssl_v1,
        &tinyrpc_tls_provider_mbedtls_v1,
    };
    return entries;
}

const std::vector<const tinyrpc_tls_provider_v1*>& resolved_providers() {
    static const std::vector<const tinyrpc_tls_provider_v1*> table = [] {
        std::vector<const tinyrpc_tls_provider_v1*> found;
        for (const Entry entry : weak_entries()) {
            if (entry == nullptr) {
                continue;  // this binary did not link that archive
            }
            const tinyrpc_tls_provider_v1* provider = entry();
            if (provider == nullptr || provider->abi_version < TINYRPC_TLS_ABI_VERSION_MIN ||
                provider->abi_version > TINYRPC_TLS_ABI_VERSION) {
                // A backend built against a revision this build does not know is refused rather
                // than read through fields that may not be there.
                continue;
            }
            found.push_back(provider);
        }
        return found;
    }();
    return table;
}

const tinyrpc_tls_provider_v1* find_provider(std::string_view name) {
    for (const tinyrpc_tls_provider_v1* provider : resolved_providers()) {
        if (name == provider->name) {
            return provider;
        }
    }
    return nullptr;
}

tinyrpc_tls_config_v1 to_abi(const Options& options, std::vector<const char*>& alpn) {
    tinyrpc_tls_config_v1 config{};
    config.role = options.role == Role::Client ? TINYRPC_TLS_ROLE_CLIENT : TINYRPC_TLS_ROLE_SERVER;
    config.certificate_chain = options.certificate_chain.c_str();
    config.private_key = options.private_key.c_str();
    config.trusted_ca = options.trusted_ca.c_str();
    config.require_client_certificate = options.require_client_certificate ? 1 : 0;
    config.verify_peer = options.verify_peer ? 1 : 0;
    config.min_version =
        options.min_version == Version::Tls13 ? TINYRPC_TLS_VERSION_13 : TINYRPC_TLS_VERSION_12;
    config.server_name = options.server_name.c_str();
    config.verify_hostname = options.verify_hostname ? 1 : 0;
    // NULL rather than "" so a provider can tell "not configured" from a path it failed to
    // read, which are different answers: one is the engine's own key, the other is a startup
    // failure.
    config.ticket_key = options.ticket_key.empty() ? nullptr : options.ticket_key.c_str();
    alpn.clear();
    alpn.reserve(options.alpn.size() + 1);
    for (const std::string& name : options.alpn) {
        alpn.push_back(name.c_str());
    }
    alpn.push_back(nullptr);
    config.alpn = alpn.data();
    return config;
}

}  // namespace

std::vector<std::string_view> available_providers() {
    std::vector<std::string_view> names;
    names.reserve(resolved_providers().size());
    for (const tinyrpc_tls_provider_v1* provider : resolved_providers()) {
        names.emplace_back(provider->name);
    }
    return names;
}

const Capabilities* find_capabilities(std::string_view name) {
    const tinyrpc_tls_provider_v1* provider = find_provider(name);
    if (provider == nullptr) {
        return nullptr;
    }
    // A table filled once per provider, so the pointer stays valid for the process rather
    // than pointing into a buffer this function reuses.
    static std::vector<std::pair<const tinyrpc_tls_provider_v1*, Capabilities>> cache;
    for (const auto& entry : cache) {
        if (entry.first == provider) {
            return &entry.second;
        }
    }
    const tinyrpc_tls_caps_v1& caps = provider->caps;
    Capabilities capabilities;
    capabilities.tls12 = caps.tls12 != 0;
    capabilities.tls13 = caps.tls13 != 0;
    capabilities.client_certificate = caps.client_certificate != 0;
    capabilities.alpn = caps.alpn != 0;
    capabilities.sni = caps.sni != 0;
    capabilities.session_reuse = caps.session_reuse != 0;
    capabilities.session_ticket_key = caps.session_ticket_key != 0;
    cache.emplace_back(provider, capabilities);
    return &cache.back().second;
}

Expected<std::shared_ptr<Context>> make_context(const TlsSettings& settings) {
    if (!settings.enabled) {
        return std::shared_ptr<Context>{};
    }
    const tinyrpc_tls_provider_v1* provider = find_provider(settings.provider);
    if (provider == nullptr) {
        // The configuration named a backend this binary does not carry. Running without it
        // would be silent plaintext, which is the one outcome this component exists to
        // prevent.
        return ErrorCode::NOT_SUPPORTED;
    }

    // The capability check lives here rather than inside a backend, so a second backend
    // cannot forget it: whatever the configuration asks for, the descriptor advertises
    // before the call.
    if (settings.options.min_version == Version::Tls13 && provider->caps.tls13 == 0) {
        return ErrorCode::NOT_SUPPORTED;
    }
    if (settings.options.require_client_certificate && provider->caps.client_certificate == 0) {
        return ErrorCode::NOT_SUPPORTED;
    }
    if (!settings.options.alpn.empty() && provider->caps.alpn == 0) {
        return ErrorCode::NOT_SUPPORTED;
    }
    if (!settings.options.server_name.empty() && provider->caps.sni == 0) {
        return ErrorCode::NOT_SUPPORTED;
    }
    // A key belongs to the side that issues tickets. The INI reader refuses one under a client too,
    // but settings can also be built by hand, and a client that carries a key it will never use
    // reads as "my material is durable" while nothing is.
    if (!settings.options.ticket_key.empty() && settings.options.role != Role::Server) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    // Asked here rather than left to the backend, so the answer is the same for every one of
    // them: a section that names a key this build cannot install stops at startup instead of
    // running with a per-process key the operator thinks they replaced.
    if (!settings.options.ticket_key.empty() && provider->caps.session_ticket_key == 0) {
        return ErrorCode::NOT_SUPPORTED;
    }

    std::vector<const char*> alpn;
    const tinyrpc_tls_config_v1 config = to_abi(settings.options, alpn);
    std::shared_ptr<Context> context = ::tinyrpc::tls::internal::adapt_context(provider, config);
    if (context == nullptr) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    return context;
}

}  // namespace tinyrpc::tls
