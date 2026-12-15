// Consumer of the installed tinyrpc::compress and tinyrpc::tls targets.
//
// Every assertion here is about linkage, not about behaviour: the components' own unit
// tests already cover what the algorithms do. What an installed package can silently get
// wrong is the link interface — a missing vendored archive, a backend that was compiled
// but whose entry symbol did not survive, a `tinyrpc::vendor_*` name nobody defined. So
// this program asks each registry what it carries and then actually round-trips a payload
// through every compressor, which is a call into each vendor archive in turn.
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/compress/registry.hpp"
#include "tinyrpc/net/tls/registry.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

// How many TLS backends the package under test is supposed to carry. An argument rather than
// a constant because the two shapes differ on purpose: a bundled build carries both, a
// system-dependency build carries whichever the packaging system provides (OpenSSL on
// Ubuntu, since mbedTLS there is 2.x and this backend needs 3.x).
constexpr int kDefaultTlsProviders = 2;

// Bytes that repeat themselves, so a compressor has something to find. Returns the size of
// the worst round trip through `name`, or zero on success.
std::size_t round_trip(std::string_view name, const tinyrpc::codec::Compressor& compressor,
                       tinyrpc::BufferView payload) {
    tinyrpc::Buffer packed;
    if (!compressor.compress(payload, packed)) {
        std::fprintf(stderr, "%s: compress failed\n", std::string(name).c_str());
        return 1;
    }
    tinyrpc::Buffer restored;
    if (!compressor.decompress(packed.view(), payload.size(), restored)) {
        std::fprintf(stderr, "%s: decompress failed\n", std::string(name).c_str());
        return 2;
    }
    if (restored.size() != payload.size()) {
        std::fprintf(stderr, "%s: round trip returned %zu of %zu bytes\n",
                     std::string(name).c_str(), restored.size(), payload.size());
        return 3;
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const int expected_tls = argc > 1 ? std::atoi(argv[1]) : kDefaultTlsProviders;
    std::string payload;
    payload.reserve(4096);
    for (std::size_t i = 0; i < 4096; ++i) {
        payload.push_back(static_cast<char>('a' + (i % 26)));
    }
    const tinyrpc::BufferView payload_view(payload.data(), payload.size());

    // All three providers, because "compression is on" means all three: a package that
    // shipped one of them would pass a single-algorithm check and still break a deployment
    // that configured another.
    const auto& providers = tinyrpc::compress::providers();
    if (providers.size() != 3) {
        std::fprintf(stderr, "expected 3 compressors, the package carries %zu\n", providers.size());
        return 1;
    }
    for (const auto& provider : providers) {
        auto compressor = tinyrpc::compress::make_compressor(provider.name, provider.level_min);
        if (!compressor) {
            std::fprintf(stderr, "%s: not in this build\n", std::string(provider.name).c_str());
            return 1;
        }
        if (const auto status = round_trip(provider.name, *compressor, payload_view); status != 0) {
            return static_cast<int>(status);
        }
    }

    // Every backend the package is supposed to carry, for the same reason: the entry symbols
    // are weak declarations resolved by the linker, and an archive that was installed but not
    // linked is the failure this check exists for.
    const auto tls = tinyrpc::tls::available_providers();
    if (static_cast<int>(tls.size()) != expected_tls) {
        std::fprintf(stderr, "expected %d TLS providers, the package carries %zu\n", expected_tls,
                     tls.size());
        return 1;
    }

    std::printf("compression=%zu tls=%zu\n", providers.size(), tls.size());
    return 0;
}