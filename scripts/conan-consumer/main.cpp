#include <tinyrpc/tinyrpc.hpp>

#include <cstddef>
#include <cstdio>
#include <string>
#include <string_view>

// A package that installs but does not compile is the failure this consumer exists to
// catch, so it does not just include the headers: it builds a Buffer, asks for an error
// name, checks the version it was compiled against and, depending on the feature
// combination, exercises the component registries that were linked.
//
// TINYRPC_EXPECTED_VERSION comes from CMake, which the check script fills from
// include/tinyrpc/version.hpp. Comparing against it is the one assertion that proves the
// headers in the package are the headers the recipe claimed to package.
#ifndef TINYRPC_EXPECTED_VERSION
#error "TINYRPC_EXPECTED_VERSION must be defined by the build"
#endif
#if !defined(TINYRPC_EXPECT_HEADER_ONLY) || !defined(TINYRPC_EXPECT_COMPRESSION) || \
    !defined(TINYRPC_EXPECT_TLS)
#error "the package feature expectations must be defined by the build"
#endif

#if TINYRPC_EXPECT_HEADER_ONLY
#if !defined(TINYRPC_HEADER_ONLY)
#error "the header-only package target did not propagate TINYRPC_HEADER_ONLY=1"
#endif
#elif defined(TINYRPC_HEADER_ONLY)
#error "a compiled-core package target unexpectedly propagated TINYRPC_HEADER_ONLY=1"
#endif

namespace {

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

int main() {
    // Header-only means the whole library is bytes in headers: if the include path or the
    // exported target were wrong, either this does not compile or it links against nothing
    // and dies here with an undefined symbol.
    tinyrpc::Buffer buffer;
    // std::string_view spelled out on purpose: a bare literal converts to both
    // BufferView and string_view, and the overload set stays ambiguous. A consumer
    // hitting this would file the same bug, so the sample does not hide it.
    buffer.append(std::string_view("tinyrpc"));
    if (buffer.size() != 7U) {
        std::fprintf(stderr, "buffer kept %zu bytes, expected 7\n", buffer.size());
        return 1;
    }

    const std::string_view name = tinyrpc::to_string(tinyrpc::ErrorCode::RESOURCE_EXHAUSTED);
    if (name.empty()) {
        std::fprintf(stderr, "to_string() returned nothing\n");
        return 1;
    }

    std::size_t compression_count = 0;
#if TINYRPC_EXPECT_COMPRESSION
    std::string payload(4096, 'x');
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<char>('a' + (i % 26));
    }
    const tinyrpc::BufferView payload_view(payload.data(), payload.size());
    const auto& compressors = tinyrpc::compress::providers();
    if (compressors.size() != 3U) {
        std::fprintf(stderr, "expected 3 compressors, the package carries %zu\n",
                     compressors.size());
        return 2;
    }
    for (const auto& provider : compressors) {
        auto compressor = tinyrpc::compress::make_compressor(provider.name, provider.level_min);
        if (!compressor) {
            std::fprintf(stderr, "%s: compressor is not in this build\n",
                         std::string(provider.name).c_str());
            return 3;
        }
        if (const auto status = round_trip(provider.name, *compressor, payload_view); status != 0) {
            return 4;
        }
    }
    compression_count = compressors.size();
#endif

    std::size_t tls_count = 0;
#if TINYRPC_EXPECT_TLS
    const auto tls_providers = tinyrpc::tls::available_providers();
    if (tls_providers.size() != 2U) {
        std::fprintf(stderr, "expected 2 TLS providers, the package carries %zu\n",
                     tls_providers.size());
        return 5;
    }
    tls_count = tls_providers.size();
#endif

    const std::string_view version = tinyrpc::version();
    std::printf("tinyrpc %.*s (expected %s) header-only=%d compression=%zu tls=%zu\n",
                static_cast<int>(version.size()), version.data(), TINYRPC_EXPECTED_VERSION,
                TINYRPC_EXPECT_HEADER_ONLY, compression_count, tls_count);
    if (version != std::string_view(TINYRPC_EXPECTED_VERSION)) {
        std::fprintf(stderr,
                     "the package's headers report a different version than the one\n"
                     "the recipe was built from\n");
        return 6;
    }

    // The comparison the release policy tells consumers to use for workarounds has to be
    // usable from a consumer's build, not just from this repository's tests.
    static_assert(tinyrpc::version_at_least(0, 0, 0), "any release is at least 0.0.0");
    return 0;
}