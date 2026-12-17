#ifndef TINYRPC_COMPRESS_ZSTD_COMPRESSOR_HPP
#define TINYRPC_COMPRESS_ZSTD_COMPRESSOR_HPP

#include <memory>

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/constants.hpp"

namespace tinyrpc::compress::internal {

// A zstd compressor over one connection's payloads.
//
// This is the only part of the framework that links a third-party library, and it
// links it statically: `libzstd_static` comes from the pinned source archive that
// `cmake/Dependencies.cmake` fetches, because a framework that ships as a static
// library and loads a shared libzstd at run time is a deployment surprise waiting
// for the first host without that package. The header itself includes no zstd
// declaration, so a consumer that only calls the factory never needs the include
// path of the dependency.
//
// One compressor instance is shared by every connection of a process: zstd's
// context is per call, not per stream, so there is nothing to keep between calls.
//
// `level` is zstd's own scale, 1 (fastest) to 19 (smallest). The default trades
// about 3x the CPU of the fastest setting for a few percent of ratio, which is the
// wrong trade on a request path: payloads here are small and the connection is
// already multiplexed.
std::shared_ptr<const codec::Compressor> make_zstd_compressor(int level = RPC_ZSTD_LEVEL);

}  // namespace tinyrpc::compress::internal

#endif  // TINYRPC_COMPRESS_ZSTD_COMPRESSOR_HPP
