#ifndef TINYRPC_EXAMPLES_TLS_STARTUP_HPP
#define TINYRPC_EXAMPLES_TLS_STARTUP_HPP

// The one startup step both samples share: a configuration file in, an assembly out.
//
// The library refuses a `[tls]` section this build cannot honour and names the key it read.
// What it cannot know is which file the section came from, and that is the first thing an
// operator needs when a process will not start -- so the samples print `path: section [tls]
// refused: <reason>` on stderr and return non-zero .Both call this before any listener or
// dial exists, which is why a refused start leaves nothing bound and nothing connected.

#include <cstdio>
#include <string>
#include <string_view>
#include <utility>

#include "tinyrpc/config/ini.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/tls/assembly.hpp"
#include "tinyrpc/net/tls/config.hpp"

namespace tinyrpc::examples {

// Where the shipped sample lives when the caller names none: the source tree, built from the
// define the target carries, so `./build/.../tinyrpc_example_tls_server` finds `server.ini`
// without being told where the checkout is.
inline std::string default_config_path(std::string_view file) {
    std::string path(TINYRPC_SOURCE_DIR);
    path += "/examples/";
    path += file;
    return path;
}

// A parsed document and the assembly resolved from its `[tls]` section. The document stays
// alive because the samples read their listener and endpoint from the same file, which is the
// point of parsing a file at all rather than hard-coding an address.
struct Startup {
    config::IniDocument document;
    tls::Assembly assembly;
};

inline Expected<Startup> load_startup(const std::string& path) {
    auto document = config::IniDocument::load_file(path);
    if (!document) {
        std::fprintf(stderr, "%s: cannot read the configuration\n", path.c_str());
        return document.error();
    }
    auto assembly = tls::make_assembly(document.value(), tls::keys::SECTION);
    if (!assembly) {
        // The library already logged the key it refused; this line adds the file. Both reach
        // the same stderr, so an operator reading either one gets the pair -- but only if the
        // first one is out of the asynchronous queue before this process leaves, and the
        // process-wide logger is deliberately never destroyed. Without this flush the code
        // below can be the only line left, which is a refusal with its reason missing.
        log::logger().flush();
        const std::string_view reason = to_string(assembly.error());
        std::fprintf(stderr, "%s: section [%.*s] refused: %.*s\n", path.c_str(),
                     static_cast<int>(tls::keys::SECTION.size()), tls::keys::SECTION.data(),
                     static_cast<int>(reason.size()), reason.data());
        return assembly.error();
    }
    // One line either way. A plaintext start has a description too, and printing only the TLS
    // one would make "no line at all" mean two different things.
    std::fprintf(stdout, "%s: [tls] %s\n", path.c_str(), assembly.value().describe().c_str());
    return Startup{std::move(document).value(), std::move(assembly).value()};
}

}  // namespace tinyrpc::examples

#endif  // TINYRPC_EXAMPLES_TLS_STARTUP_HPP
