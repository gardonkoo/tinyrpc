#ifndef TINYRPC_NET_TLS_CONFIG_HPP
#define TINYRPC_NET_TLS_CONFIG_HPP

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/config/ini.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/net/tls/tls_options.hpp"

namespace tinyrpc::tls {

// The keys of the `[tls]` section. They are spelled once, here: the resolver, the error
// messages and the documentation test all read these names, so a key cannot survive in one
// place after it has been renamed in another.
namespace keys {

inline constexpr std::string_view SECTION = "tls";
inline constexpr std::string_view ENABLED = "enabled";
inline constexpr std::string_view PROVIDER = "provider";
inline constexpr std::string_view ROLE = "role";
inline constexpr std::string_view CERTIFICATE_CHAIN = "certificate_chain";
inline constexpr std::string_view PRIVATE_KEY = "private_key";
inline constexpr std::string_view TRUSTED_CA = "trusted_ca";
inline constexpr std::string_view REQUIRE_CLIENT_CERTIFICATE = "require_client_certificate";
inline constexpr std::string_view VERIFY_PEER = "verify_peer";
inline constexpr std::string_view VERIFY_HOSTNAME = "verify_hostname";
inline constexpr std::string_view MIN_VERSION = "min_version";
inline constexpr std::string_view ALPN = "alpn";
inline constexpr std::string_view SERVER_NAME = "server_name";
inline constexpr std::string_view TICKET_KEY = "ticket_key";
inline constexpr std::string_view RELOAD_INTERVAL = "reload_interval";

// Every key the section accepts. Anything else in `[tls]` is refused by name: a misspelled
// `certificate_chn` would otherwise leave `certificate_chain` empty and quietly change what
// the process does. No other section does this -- the INI dialect carries no schema -- but a
// section that decides whether traffic is encrypted can afford to be the exception.
inline constexpr std::array<std::string_view, 14> KNOWN_KEYS = {
    ENABLED,
    PROVIDER,
    ROLE,
    CERTIFICATE_CHAIN,
    PRIVATE_KEY,
    TRUSTED_CA,
    REQUIRE_CLIENT_CERTIFICATE,
    VERIFY_PEER,
    VERIFY_HOSTNAME,
    MIN_VERSION,
    ALPN,
    SERVER_NAME,
    TICKET_KEY,
    RELOAD_INTERVAL,
};

}  // namespace keys

namespace detail {

inline Expected<Role> parse_role(std::string_view text) {
    if (text == "server") {
        return Role::Server;
    }
    if (text == "client") {
        return Role::Client;
    }
    TINYRPC_LOG_ERROR("[tls] role '%.*s' is neither server nor client",
                      static_cast<int>(text.size()), text.data());
    return ErrorCode::CONFIG_PARSE_ERROR;
}

inline Expected<Version> parse_min_version(std::string_view text) {
    if (text == "1.2") {
        return Version::Tls12;
    }
    if (text == "1.3") {
        return Version::Tls13;
    }
    TINYRPC_LOG_ERROR("[tls] min_version '%.*s' is neither 1.2 nor 1.3",
                      static_cast<int>(text.size()), text.data());
    return ErrorCode::CONFIG_PARSE_ERROR;
}

// Comma separated protocol names, most wanted first. A trailing comma or a doubled one is a
// typo that would otherwise offer the empty name, which no peer can accept.
inline Expected<std::vector<std::string>> parse_alpn(std::string_view text) {
    std::vector<std::string> protocols;
    std::size_t begin = 0;
    while (begin <= text.size()) {
        std::size_t end = text.find(',', begin);
        if (end == std::string_view::npos) {
            end = text.size();
        }
        const std::string_view item = text.substr(begin, end - begin);
        if (item.empty()) {
            TINYRPC_LOG_ERROR("[tls] alpn has an empty protocol name");
            return ErrorCode::CONFIG_PARSE_ERROR;
        }
        protocols.emplace_back(item);
        if (end == text.size()) {
            break;
        }
        begin = end + 1;
    }
    return protocols;
}

}  // namespace detail

// Resolves the `[tls]` section into the settings the rest of the process reads. The
// environment is not consulted: what a process trusts, and on which port it promises TLS,
// belongs in the same file as every other deployment decision.
//
// A document without the section is a plain TCP listener with the defaults below. Values are
// checked whether or not `enabled` is true, so a section that could not be honoured is
// refused at startup rather than on the day someone flips the switch; only the presence
// checks follow the switch, because a disabled section has no material to demand.
//
// A key the section does not know is a startup error, not a comment. Everything else in this
// project ignores unknown keys because the INI dialect carries no schema; here the key list
// is exhaustive and `keys::KNOWN_KEYS` is the list.
inline Expected<TlsSettings> parse_tls_settings(const config::IniDocument& document,
                                                std::string_view section = keys::SECTION) {
    TlsSettings settings;
    if (!document.has_section(section)) {
        return settings;
    }

    for (const std::string& name : document.key_names(section)) {
        if (std::find(keys::KNOWN_KEYS.begin(), keys::KNOWN_KEYS.end(), name) ==
            keys::KNOWN_KEYS.end()) {
            TINYRPC_LOG_ERROR(
                "[tls] unknown key '%s'; the section accepts %zu keys, listed in "
                "tinyrpc/net/tls/config.hpp",
                name.c_str(), keys::KNOWN_KEYS.size());
            return ErrorCode::CONFIG_PARSE_ERROR;
        }
    }

    if (document.has_key(section, keys::ENABLED)) {
        const auto enabled = document.get_bool(section, keys::ENABLED);
        if (!enabled) {
            return enabled.error();
        }
        settings.enabled = enabled.value();
    }
    if (document.has_key(section, keys::PROVIDER)) {
        const auto provider = document.get(section, keys::PROVIDER);
        if (!provider) {
            return provider.error();
        }
        settings.provider.assign(provider.value());
    }
    if (document.has_key(section, keys::ROLE)) {
        const auto role_text = document.get(section, keys::ROLE);
        if (!role_text) {
            return role_text.error();
        }
        const auto role = detail::parse_role(role_text.value());
        if (!role) {
            return role.error();
        }
        settings.options.role = role.value();
    }
    if (document.has_key(section, keys::CERTIFICATE_CHAIN)) {
        const auto chain = document.get(section, keys::CERTIFICATE_CHAIN);
        if (!chain) {
            return chain.error();
        }
        settings.options.certificate_chain.assign(chain.value());
    }
    if (document.has_key(section, keys::PRIVATE_KEY)) {
        const auto key = document.get(section, keys::PRIVATE_KEY);
        if (!key) {
            return key.error();
        }
        settings.options.private_key.assign(key.value());
    }
    if (document.has_key(section, keys::TRUSTED_CA)) {
        const auto ca = document.get(section, keys::TRUSTED_CA);
        if (!ca) {
            return ca.error();
        }
        settings.options.trusted_ca.assign(ca.value());
    }
    if (document.has_key(section, keys::REQUIRE_CLIENT_CERTIFICATE)) {
        const auto required = document.get_bool(section, keys::REQUIRE_CLIENT_CERTIFICATE);
        if (!required) {
            return required.error();
        }
        settings.options.require_client_certificate = required.value();
    }
    if (document.has_key(section, keys::VERIFY_PEER)) {
        const auto verify = document.get_bool(section, keys::VERIFY_PEER);
        if (!verify) {
            return verify.error();
        }
        settings.options.verify_peer = verify.value();
    }
    if (document.has_key(section, keys::VERIFY_HOSTNAME)) {
        const auto verify = document.get_bool(section, keys::VERIFY_HOSTNAME);
        if (!verify) {
            return verify.error();
        }
        settings.options.verify_hostname = verify.value();
    }
    if (document.has_key(section, keys::MIN_VERSION)) {
        const auto text = document.get(section, keys::MIN_VERSION);
        if (!text) {
            return text.error();
        }
        const auto version = detail::parse_min_version(text.value());
        if (!version) {
            return version.error();
        }
        settings.options.min_version = version.value();
    }
    if (document.has_key(section, keys::ALPN)) {
        const auto text = document.get(section, keys::ALPN);
        if (!text) {
            return text.error();
        }
        const auto protocols = detail::parse_alpn(text.value());
        if (!protocols) {
            return protocols.error();
        }
        settings.options.alpn = protocols.value();
    }
    if (document.has_key(section, keys::SERVER_NAME)) {
        const auto name = document.get(section, keys::SERVER_NAME);
        if (!name) {
            return name.error();
        }
        settings.options.server_name.assign(name.value());
    }
    if (document.has_key(section, keys::TICKET_KEY)) {
        const auto path = document.get(section, keys::TICKET_KEY);
        if (!path) {
            return path.error();
        }
        settings.options.ticket_key.assign(path.value());
    }
    // Seconds. Zero is the documented "off", so it is accepted rather than refused; everything
    // outside the range in `constants.hpp` is out of range, including a negative number, because a
    // timer asked to fire every -5 seconds would either spin or silently do nothing.
    if (document.has_key(section, keys::RELOAD_INTERVAL)) {
        const auto seconds = document.get_int(section, keys::RELOAD_INTERVAL);
        if (!seconds) {
            return seconds.error();
        }
        if (seconds.value() < 0 ||
            seconds.value() > static_cast<std::int64_t>(RPC_TLS_RELOAD_INTERVAL_MAX_SECONDS)) {
            TINYRPC_LOG_ERROR("[tls] reload_interval %lld is outside 0..%u seconds",
                              static_cast<long long>(seconds.value()),
                              RPC_TLS_RELOAD_INTERVAL_MAX_SECONDS);
            return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
        }
        if (seconds.value() > 0 &&
            seconds.value() < static_cast<std::int64_t>(RPC_TLS_RELOAD_INTERVAL_MIN_SECONDS)) {
            TINYRPC_LOG_ERROR("[tls] reload_interval %lld is shorter than the %u second floor",
                              static_cast<long long>(seconds.value()),
                              RPC_TLS_RELOAD_INTERVAL_MIN_SECONDS);
            return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
        }
        settings.reload_interval = std::chrono::seconds(seconds.value());
    }

    // `provider` is a name, and an empty name names nothing. Refused whether or not TLS is
    // on, the same way an unknown role is: a half-written block should not read as configured.
    if (settings.provider.empty()) {
        TINYRPC_LOG_ERROR("[tls] provider is empty; name a backend from available_providers()");
        return ErrorCode::CONFIG_PARSE_ERROR;
    }

    if (!settings.enabled) {
        return settings;
    }

    if (settings.options.role == Role::Server) {
        if (settings.options.certificate_chain.empty()) {
            TINYRPC_LOG_ERROR("[tls] enabled server has no certificate_chain");
            return ErrorCode::CONFIG_KEY_NOT_FOUND;
        }
        if (settings.options.private_key.empty()) {
            TINYRPC_LOG_ERROR("[tls] enabled server has no private_key");
            return ErrorCode::CONFIG_KEY_NOT_FOUND;
        }
    }
    if (settings.options.role == Role::Client && settings.options.verify_peer &&
        settings.options.trusted_ca.empty()) {
        TINYRPC_LOG_ERROR("[tls] a verifying client has no trusted_ca");
        return ErrorCode::CONFIG_KEY_NOT_FOUND;
    }
    // A client that checks the chain but not the name accepts any certificate a trusted CA
    // ever signed, which is the mismatch the check exists for. Both ways out are named, so
    // the operator chooses rather than inherits the weaker one.
    if (settings.options.role == Role::Client && settings.options.verify_peer &&
        settings.options.verify_hostname && settings.options.server_name.empty()) {
        TINYRPC_LOG_ERROR(
            "[tls] a verifying client has no server_name to check; set server_name, or set "
            "verify_hostname = false to check the chain only");
        return ErrorCode::CONFIG_KEY_NOT_FOUND;
    }
    // A ticket key belongs to the side that issues tickets. Writing one under a client would
    // read as "this client's material is durable", which it is not: the client stores what the
    // server wrapped and has no key of its own.
    if (!settings.options.ticket_key.empty() && settings.options.role != Role::Server) {
        TINYRPC_LOG_ERROR(
            "[tls] ticket_key is a server-side file; this section is a client. Remove it, or "
            "make the section a server if it is meant to issue durable tickets");
        return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
    }
    return settings;
}

}  // namespace tinyrpc::tls

#endif  // TINYRPC_NET_TLS_CONFIG_HPP
