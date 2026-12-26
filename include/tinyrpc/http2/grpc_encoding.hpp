#ifndef TINYRPC_HTTP2_GRPC_ENCODING_HPP
#define TINYRPC_HTTP2_GRPC_ENCODING_HPP

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/compress/registry.hpp"
#include "tinyrpc/http2/client.hpp"

namespace tinyrpc::http2 {

// The `grpc-accept-encoding` list a client can honestly send: one entry per compressor this build
// carries, named the way gRPC names it and paired with the decoder that reads it back.
//
// A peer may only answer compressed in a coding the caller advertised, and this client only decodes
// what is in `ClientOptions::accept_encodings` -- the two halves are one table, which is why the
// table is built here instead of being enumerated by hand at every call site:
//
//   ClientOptions options;
//   options.accept_encodings = grpc_accept_encodings();
//
// What is advertised is what this build can decode, and nothing else. `identity` is not among them:
// an uncompressed reply carries a zero flag byte and is read without a decoder, so listing a coding
// for it would name a transform that never runs.
//
// Each entry is built at the low end of its algorithm's own scale. These objects are only ever
// asked to decode, which no level changes, while a caller that also *sends* compressed names its
// own level through `ClientOptions::request_compressor`.
//
// The names are the registry's, which are the wire names: `gzip` and `zstd` are gRPC's own codings,
// and `lz4` is this tree's extension in the same shape. A peer that does not carry `lz4` simply
// will not choose it, which is exactly what advertising a coding means.
inline std::vector<AcceptedEncoding> grpc_accept_encodings() {
    const std::vector<compress::Provider>& providers = compress::providers();
    std::vector<AcceptedEncoding> encodings;
    encodings.reserve(providers.size());
    for (const compress::Provider& provider : providers) {
        std::shared_ptr<const codec::Compressor> decoder = provider.create(provider.level_min);
        if (decoder == nullptr) {
            // A provider whose factory declines is one this build cannot decode with, so it is not
            // advertised: a name the peer may use but this side cannot read is worse than a shorter
            // list.
            continue;
        }
        encodings.push_back(AcceptedEncoding{std::string(provider.name), std::move(decoder)});
    }
    return encodings;
}

}  // namespace tinyrpc::http2

#endif  // TINYRPC_HTTP2_GRPC_ENCODING_HPP
