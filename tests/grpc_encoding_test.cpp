// The client's advertised list, decided without a socket: what it names is exactly what this build
// can decode, and every entry really reads back a block the same algorithm wrote.
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/compress/registry.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/grpc_encoding.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::Expected;
using tinyrpc::codec::Compressor;
using tinyrpc::compress::Provider;
using tinyrpc::compress::providers;
using tinyrpc::http2::AcceptedEncoding;
using tinyrpc::http2::grpc_accept_encodings;

// One entry per compressor in this build, in the registry's order, and each one reads back a block
// its own algorithm produced. A table built by hand drifts here first: a provider added to the
// registry and not to the table would make the client refuse a reply it could have read.
TEST(GrpcEncodingTest, AdvertisesExactlyWhatThisBuildCanDecode) {
    const std::vector<AcceptedEncoding> encodings = grpc_accept_encodings();
    ASSERT_EQ(encodings.size(), providers().size()) << "one entry per provider, and nothing else";

    const std::string payload(4096, 'q');
    for (std::size_t index = 0; index < providers().size(); ++index) {
        const Provider& provider = providers()[index];
        ASSERT_EQ(encodings[index].name, std::string(provider.name))
            << "the registry's order is the order the peer reads";
        ASSERT_NE(encodings[index].compressor, nullptr) << provider.name;

        const std::shared_ptr<const Compressor> writer = provider.create(provider.level_min);
        ASSERT_NE(writer, nullptr) << provider.name;
        Buffer block;
        const Expected<void> squeezed = writer->compress(BufferView(payload), block);
        ASSERT_TRUE(squeezed.has_value())
            << provider.name << ": " << tinyrpc::to_string(squeezed.error());

        Buffer plain;
        const Expected<void> decoded =
            encodings[index].compressor->decompress(block.view(), payload.size(), plain);
        ASSERT_TRUE(decoded.has_value())
            << provider.name << ": " << tinyrpc::to_string(decoded.error());
        EXPECT_EQ(plain.to_string(), payload) << provider.name;
    }
}

// Nothing is advertised for the transform that never runs: an uncompressed reply carries a zero
// flag byte and is read without a decoder, so an `identity` entry would name a step no entry
// performs.
TEST(GrpcEncodingTest, DoesNotAdvertiseIdentity) {
    for (const AcceptedEncoding& encoding : grpc_accept_encodings()) {
        EXPECT_NE(encoding.name, "identity");
    }
}

}  // namespace
