#ifndef TINYRPC_COMPRESS_REGISTRY_HPP
#define TINYRPC_COMPRESS_REGISTRY_HPP

#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

#include "tinyrpc/codec/compression.hpp"

namespace tinyrpc::compress {

// The compressors this build can actually produce.
//
// A table rather than self registration, and that is deliberate. A static library only
// contributes the object files something refers to, and a translation unit whose only
// purpose is a static initializer that registers a provider is exactly the one the linker
// drops — so the provider would silently vanish from a build that links it. Here the
// table and the providers are compiled into the same component, which makes "linked in"
// and "listed" the same fact, with no whole-archive flag and no initialization order to
// reason about.
//
// Adding an algorithm is therefore a new source file in that component plus a row here,
// and nothing else in the tree changes: the feature bit it stands for is already the
// contract with the peer.
struct Provider {
    std::string_view name;
    // The feature bit this provider stands for, advertised in the PING. Zero means the
    // provider is a local choice only and never travels.
    std::uint32_t feature;
    // The levels this algorithm accepts, on its own scale. A configured level outside them
    // is a configuration error, not something to clamp: clamping silently turns "9" written
    // for zstd into "9" for gzip, which is a different effort than the operator asked for.
    int level_min;
    int level_max;
    std::shared_ptr<const codec::Compressor> (*create)(int level);
};

const std::vector<Provider>& providers();

// Names this build can produce, for a configuration check at startup instead of a
// surprise on the first connection.
std::vector<std::string_view> available_providers();

// Null when `name` is not in this build. Null is the honest answer: "this binary cannot
// compress with that algorithm" is a configuration error at startup, not a runtime
// condition to paper over.
std::shared_ptr<const codec::Compressor> make_compressor(std::string_view name, int level);

}  // namespace tinyrpc::compress

#endif  // TINYRPC_COMPRESS_REGISTRY_HPP
