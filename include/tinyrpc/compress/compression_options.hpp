#ifndef TINYRPC_COMPRESS_COMPRESSION_OPTIONS_HPP
#define TINYRPC_COMPRESS_COMPRESSION_OPTIONS_HPP

#include <cctype>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"

namespace tinyrpc::compress {

// Runtime configuration of payload compression.
//
// The build decides which providers exist; this decides which one a process uses, whether
// it uses any, and at what effort. Both are needed and neither substitutes for the other:
// a build that carries three algorithms still has to be told which one to run, and a
// runtime that asks for an algorithm the build does not carry has to fail at startup
// rather than degrade into plaintext without anyone noticing.
//
// Resolution keeps its distance from the wire: `enabled` is what puts the feature bit into
// the PING, so "off" means "advertise nothing" and a peer keeps sending plain payloads.
// There is no state in which this process advertises a bit it will not honour.
struct CompressionOptions {
    bool enabled = false;
    std::string provider = "zstd";
    int level = RPC_ZSTD_LEVEL;
};

// Defaults, overridden by the environment. Reads:
//
//   TINYRPC_COMPRESSION            on | off            (default off)
//   TINYRPC_COMPRESSION_PROVIDER   a name from available_providers()  (default zstd)
//   TINYRPC_COMPRESSION_LEVEL      the provider's own range; the parser only checks the
//                                  widest range any provider accepts, and make_compressor
//                                  checks the chosen one
//
// Every value is checked here, where the error can name the variable, instead of at the
// first frame where it would look like a protocol failure. An unset variable keeps its
// default; a set but unparsable one is an error, never a silent fallback.
inline Expected<CompressionOptions> compression_options_from_environment() {
    CompressionOptions options;

    if (const char* enabled = std::getenv("TINYRPC_COMPRESSION"); enabled != nullptr) {
        const std::string_view value(enabled);
        if (value == "on" || value == "1" || value == "true") {
            options.enabled = true;
        } else if (value == "off" || value == "0" || value == "false" || value.empty()) {
            options.enabled = false;
        } else {
            return ErrorCode::INVALID_ARGUMENT;
        }
    }

    if (const char* provider = std::getenv("TINYRPC_COMPRESSION_PROVIDER");
        provider != nullptr && *provider != '\0') {
        options.provider = provider;
    }

    if (const char* level = std::getenv("TINYRPC_COMPRESSION_LEVEL");
        level != nullptr && *level != '\0') {
        const std::string_view text(level);
        int parsed = 0;
        for (const char ch : text) {
            if (std::isdigit(static_cast<unsigned char>(ch)) == 0) {
                return ErrorCode::INVALID_ARGUMENT;
            }
            parsed = parsed * 10 + (ch - '0');
            if (parsed > RPC_COMPRESSION_LEVEL_MAX) {
                // A level that cannot be honoured is not clamped here: silently running at
                // 19 when the operator asked for 50 hides a typo in a config file.
                return ErrorCode::INVALID_ARGUMENT;
            }
        }
        if (parsed < RPC_COMPRESSION_LEVEL_MIN) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        options.level = parsed;
    }

    return options;
}

// One line for the startup log, so "is it on, and with what" is answered by the process
// itself rather than by reading the deployment's environment later.
inline std::string describe(const CompressionOptions& options) {
    if (!options.enabled) {
        return "compression=off";
    }
    return "compression=" + options.provider + "(level=" + std::to_string(options.level) + ")";
}

// Turns the configuration into the compressor a server or channel installs. Null when
// compression is off. An enabled configuration naming a provider this build does not carry
// is NOT_SUPPORTED: the caller is expected to treat that as a startup failure, because a
// process that quietly runs without the compression it was configured for is a process
// whose metrics nobody can explain later.
Expected<std::shared_ptr<const codec::Compressor>> make_compressor(
    const CompressionOptions& options);

}  // namespace tinyrpc::compress

#endif  // TINYRPC_COMPRESS_COMPRESSION_OPTIONS_HPP
