#ifndef TINYRPC_NET_TLS_REGISTRY_HPP
#define TINYRPC_NET_TLS_REGISTRY_HPP

#include <memory>
#include <string_view>
#include <vector>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/net/tls/tls_options.hpp"

namespace tinyrpc::tls {

// The backends this binary actually carries.
//
// Discovery is by linkage, not by a compile-time list: every backend archive exports one
// entry symbol (`tinyrpc_tls_provider_<name>_v1`), the core declares those symbols weak, and
// a symbol no archive defined resolves to null. So linking `libtinyrpc_tls_mbedtls.a` adds
// the provider, leaving it out removes it, and neither case recompiles anything: "which
// backends exist" is a property of the binary at run time.
//
// Adding a backend is therefore: one source file exporting the ABI, one row in the weak
// table in registry.cpp, one line in CMake. Nothing in the server, the channel or the
// connection learns its name.
std::vector<std::string_view> available_providers();

// The capabilities a named provider advertises, or nullptr when this binary does not carry
// it. Used to check a configuration before any certificate is loaded.
const Capabilities* find_capabilities(std::string_view name);

// Resolves the configuration into the context a server or a channel installs. Null when TLS
// is off. An enabled configuration naming a provider this binary does not carry is
// NOT_SUPPORTED: the caller treats that as a startup failure, because a process quietly
// running without the encryption it was configured for is a process nobody can explain
// later.
Expected<std::shared_ptr<Context>> make_context(const TlsSettings& settings);

}  // namespace tinyrpc::tls

#endif  // TINYRPC_NET_TLS_REGISTRY_HPP
