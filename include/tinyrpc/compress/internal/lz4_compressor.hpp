#ifndef TINYRPC_COMPRESS_LZ4_COMPRESSOR_HPP
#define TINYRPC_COMPRESS_LZ4_COMPRESSOR_HPP

#include <memory>

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/constants.hpp"

namespace tinyrpc::compress::internal {

// An lz4 compressor over one connection's payloads.
//
// The third provider, and the one that makes the trade-off visible: lz4 gives up ratio for
// speed, which is the right choice for a request path that is already latency bound and the
// wrong one for an archive. Selecting it is a deployment decision, expressed in the runtime
// configuration and advertised as its own feature bit, so a peer never has to guess.
//
// lz4's block format carries no metadata at all: not the original size, not a magic number.
// This provider therefore writes four little endian bytes of original size in front of the
// block, which is what lets the receiver check its bound *before* allocating, exactly as the
// other two providers do. The prefix is part of this protocol's block, not of lz4.
//
// `level` is lz4's acceleration factor: 1 is the default balance, higher is faster and
// smaller-ratio. zlib's 9 and lz4's 9 are both "as configured", not the same effort.
std::shared_ptr<const codec::Compressor> make_lz4_compressor(int level = RPC_LZ4_LEVEL);

}  // namespace tinyrpc::compress::internal

#endif  // TINYRPC_COMPRESS_LZ4_COMPRESSOR_HPP
