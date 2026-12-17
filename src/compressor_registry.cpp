#include "tinyrpc/compress/registry.hpp"

#include <memory>
#include <string_view>
#include <vector>

#include "tinyrpc/compress/compression_options.hpp"
#include "tinyrpc/compress/internal/gzip_compressor.hpp"
#include "tinyrpc/compress/internal/lz4_compressor.hpp"
#include "tinyrpc/compress/internal/zstd_compressor.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"

namespace tinyrpc::compress {
namespace {

// The providers this component was compiled with. Adding one is a row here plus its
// source file, and nothing in the core notices: the feature bit is already the wire
// contract.
const std::vector<Provider>& provider_table() {
    static const std::vector<Provider> table{
        Provider{"zstd", RPC_FEATURE_ZSTD_COMPRESSION, RPC_ZSTD_LEVEL_MIN, RPC_ZSTD_LEVEL_MAX,
                 &::tinyrpc::compress::internal::make_zstd_compressor},
        Provider{"gzip", RPC_FEATURE_GZIP_COMPRESSION, RPC_GZIP_LEVEL_MIN, RPC_GZIP_LEVEL_MAX,
                 &::tinyrpc::compress::internal::make_gzip_compressor},
        Provider{"lz4", RPC_FEATURE_LZ4_COMPRESSION, RPC_LZ4_LEVEL_MIN, RPC_LZ4_LEVEL_MAX,
                 &::tinyrpc::compress::internal::make_lz4_compressor},
    };
    return table;
}

}  // namespace

const std::vector<Provider>& providers() {
    return provider_table();
}

std::vector<std::string_view> available_providers() {
    std::vector<std::string_view> names;
    names.reserve(provider_table().size());
    for (const Provider& provider : provider_table()) {
        names.push_back(provider.name);
    }
    return names;
}

std::shared_ptr<const codec::Compressor> make_compressor(std::string_view name, int level) {
    for (const Provider& provider : provider_table()) {
        if (provider.name == name) {
            return provider.create(level);
        }
    }
    return nullptr;
}

Expected<std::shared_ptr<const codec::Compressor>> make_compressor(
    const CompressionOptions& options) {
    if (!options.enabled) {
        return std::shared_ptr<const codec::Compressor>{};
    }
    for (const Provider& provider : provider_table()) {
        if (provider.name != options.provider) {
            continue;
        }
        // The level is checked against the chosen algorithm's own scale: 9 is the slowest
        // gzip and the slowest zstd, but anything above 9 only means something to zstd.
        if (options.level < provider.level_min || options.level > provider.level_max) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        return provider.create(options.level);
    }
    return ErrorCode::NOT_SUPPORTED;
}

}  // namespace tinyrpc::compress
