#include <tinyrpc/tinyrpc.hpp>

#include <cstdio>
#include <string_view>

// A package that installs but does not compile is the failure this consumer exists to
// catch, so it does not just include the headers: it builds a Buffer, asks for an error
// name and checks the version it was compiled against.
//
// TINYRPC_EXPECTED_VERSION comes from CMake, which the check script fills from
// include/tinyrpc/version.hpp. Comparing against it is the one assertion that proves the
// headers in the package are the headers the recipe claimed to package.
#ifndef TINYRPC_EXPECTED_VERSION
#error "TINYRPC_EXPECTED_VERSION must be defined by the build"
#endif

#if defined(TINYRPC_EXPECT_HEADER_ONLY) && !defined(TINYRPC_HEADER_ONLY)
#error "the header-only package target did not propagate TINYRPC_HEADER_ONLY=1"
#endif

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

    const std::string_view version = tinyrpc::version();
    std::printf("tinyrpc %.*s (expected %s)\n", static_cast<int>(version.size()), version.data(),
                TINYRPC_EXPECTED_VERSION);
    if (version != std::string_view(TINYRPC_EXPECTED_VERSION)) {
        std::fprintf(stderr,
                     "the package's headers report a different version than the one\n"
                     "the recipe was built from\n");
        return 1;
    }

    // The comparison the release policy tells consumers to use for workarounds has to be
    // usable from a consumer's build, not just from this repository's tests.
    static_assert(tinyrpc::version_at_least(0, 0, 0), "any release is at least 0.0.0");
    return 0;
}
