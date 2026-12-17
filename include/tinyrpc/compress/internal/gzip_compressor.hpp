#ifndef TINYRPC_COMPRESS_GZIP_COMPRESSOR_HPP
#define TINYRPC_COMPRESS_GZIP_COMPRESSOR_HPP

#include <memory>

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/constants.hpp"

namespace tinyrpc::compress::internal {

// A gzip compressor over one connection's payloads.
//
// The second provider, and the reason the seam exists: the wire carries a feature bit per
// algorithm, so a peer that only has zstd and a peer that only has gzip still find a
// common one, and a deployment can pick by configuration instead of by rebuild. The bytes
// are a real gzip member (RFC 1952), not a bare deflate stream, so an operator can take a
// captured payload to `gunzip` without a conversion step.
//
// zlib is linked statically, the same as zstd: a process that links tinyrpc must not need
// libz installed on the host. `level` is zlib's own scale, 1 (fastest) to 9 (smallest);
// the default is the fast end, because these payloads sit on a request path.
std::shared_ptr<const codec::Compressor> make_gzip_compressor(int level = RPC_GZIP_LEVEL);

}  // namespace tinyrpc::compress::internal

#endif  // TINYRPC_COMPRESS_GZIP_COMPRESSOR_HPP
