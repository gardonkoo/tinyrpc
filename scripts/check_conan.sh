#!/usr/bin/env bash
#
# Builds the Conan package and consumes it, the way a stranger with a `conanfile.txt`
# would. `conan create` alone only proves the recipe can be built; a package is worth
# what `find_package` can do with it, so this script also builds a small consumer
# against the installed CMake config and runs it.
#
# Usage:
#   scripts/check_conan.sh [/path/to/conan]
#
# The Conan binary is an argument rather than an assumption because CI installs it into
# a throwaway virtualenv; nothing in this repository depends on Conan being on PATH.
#
# Requires: conan >= 2, cmake, a C++17 compiler, python3 (Conan needs one).
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
conan="${1:-conan}"
consumer_src="${root}/scripts/conan-consumer"
header="${root}/include/tinyrpc/version.hpp"

fail() {
    echo "check_conan: $*" >&2
    exit 1
}

command -v "${conan}" >/dev/null 2>&1 || fail "${conan} is not on PATH; pass the binary as the first argument"
[ -f "${header}" ] || fail "missing ${header}"
[ -f "${consumer_src}/CMakeLists.txt" ] || fail "missing the consumer project"

# The version is read from the header rather than kept here: this script must not become
# a second place that knows the release number.
version="$(sed -n 's/^#define TINYRPC_VERSION_MAJOR \([0-9][0-9]*\)$/\1/p' "${header}").$(sed -n 's/^#define TINYRPC_VERSION_MINOR \([0-9][0-9]*\)$/\1/p' "${header}").$(sed -n 's/^#define TINYRPC_VERSION_PATCH \([0-9][0-9]*\)$/\1/p' "${header}")"
case "${version}" in
    [0-9]*.[0-9]*.[0-9]*) ;;
    *) fail "could not read a version out of ${header}" ;;
esac

work="$(mktemp -d)"
cleanup() { rm -rf "${work}"; }
trap cleanup EXIT

echo "check_conan: conan $("${conan}" --version | head -n 1)"
echo "check_conan: version ${version}"

# A profile is what decides the compiler Conan passes to CMake. Detecting one overwrites
# a default profile a developer may have tuned, so it only happens when there is none.
if ! "${conan}" profile path default >/dev/null 2>&1; then
    echo "check_conan: no default profile, detecting one"
    "${conan}" profile detect --force
fi

# --build=missing rather than a bare create: if a dependency of the project itself is not
# in the cache, building it here is the whole point of running this in CI.
echo "check_conan: creating tinyrpc/${version}"
"${conan}" create "${root}" --build=missing

# The consumer project needs the exact version in its own conanfile.txt, and the file is
# generated so the repository never carries a second copy of the number.
consumer="${work}/consumer"
mkdir -p "${consumer}"
cp "${consumer_src}/CMakeLists.txt" "${consumer_src}/main.cpp" "${consumer}/"
cat > "${consumer}/conanfile.txt" <<EOF
[requires]
tinyrpc/${version}

[generators]
CMakeDeps
CMakeToolchain
EOF

echo "check_conan: resolving tinyrpc/${version} for the consumer"
"${conan}" install "${consumer}" --output-folder="${consumer}/build" --build=missing

# CMakeDeps writes the find files next to the toolchain in the output folder, so the
# prefix path and the toolchain file are both that folder. Pointing at them explicitly
# keeps this independent of whether CMakeToolchain happens to export a prefix path.
echo "check_conan: building the consumer"
cmake -S "${consumer}" -B "${consumer}/build" \
    -DCMAKE_TOOLCHAIN_FILE="${consumer}/build/conan_toolchain.cmake" \
    -DCMAKE_PREFIX_PATH="${consumer}/build" \
    -DCMAKE_BUILD_TYPE=Release \
    -DTINYRPC_EXPECTED_VERSION="${version}"
cmake --build "${consumer}/build" -j "$(nproc 2>/dev/null || echo 2)"

output="$("${consumer}/build/consumer")"
echo "check_conan: consumer says: ${output}"
case "${output}" in
    *"${version}"*) ;;
    *) fail "the consumer reports a version other than ${version}" ;;
esac

# The layout is part of the package: a consumer that installs with Conan and later builds
# somewhere else has to find the same files. `<Pkg>_DIR` in the consumer's cache is the
# directory the config file was found in — the generators folder here, not the package —
# so the package location is taken from the data file CMakeDeps writes, which names the
# package folder directly. Parsing Conan's own cache layout instead would break on the
# next Conan release; this file is part of the CMakeDeps contract.
data_file="$(find "${consumer}/build" -name 'tinyrpc-*-data.cmake' -print -quit)"
[ -n "${data_file}" ] || fail "no CMakeDeps data file for tinyrpc under ${consumer}/build"
package_root="$(sed -n 's/^set(tinyrpc_PACKAGE_FOLDER_[A-Z]* "\(.*\)")$/\1/p' "${data_file}" | head -n 1)"
[ -n "${package_root}" ] || fail "${data_file} does not name the package folder"

[ -f "${package_root}/include/tinyrpc/version.hpp" ] || fail "no headers in ${package_root}"
[ -f "${package_root}/include/tinyrpc/tinyrpc.hpp" ] || fail "no public umbrella header in ${package_root}"
[ -f "${package_root}/lib/cmake/tinyrpc/tinyrpcConfig.cmake" ] || fail "no CMake config in ${package_root}"
[ -f "${package_root}/licenses/LICENSE" ] || fail "no license in ${package_root}"
[ -f "${package_root}/licenses/THIRD_PARTY_NOTICES.md" ] ||
    fail "no third-party notices under licenses/ in ${package_root}"
[ -f "${package_root}/share/doc/tinyrpc/LICENSE" ] ||
    fail "no CMake-installed LICENSE in ${package_root}"
[ -f "${package_root}/share/doc/tinyrpc/THIRD_PARTY_NOTICES.md" ] ||
    fail "no CMake-installed THIRD_PARTY_NOTICES.md in ${package_root}"
grep -q "Apache License" "${package_root}/licenses/THIRD_PARTY_NOTICES.md" ||
    fail "the packaged third-party notices have no complete license texts"
grep -q "MIT License" "${package_root}/licenses/LICENSE" ||
    fail "the packaged license is not the MIT license"

# Relocated-package check: copy the Conan package out of its cache and consume it with
# plain CMake. Any build-time prefix baked into the exported targets shows up here.
relocated="${work}/tinyrpc-relocated"
cp -a "${package_root}" "${relocated}"
relocated_build="${work}/consumer-relocated"
echo "check_conan: consuming the package from a relocated copy"
cmake -S "${consumer}" -B "${relocated_build}" \
    -DCMAKE_PREFIX_PATH="${relocated}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DTINYRPC_EXPECTED_VERSION="${version}" >/dev/null
cmake --build "${relocated_build}" -j "$(nproc 2>/dev/null || echo 2)" >/dev/null
relocated_output="$("${relocated_build}/consumer")"
case "${relocated_output}" in
    *"${version}"*) ;;
    *) fail "the relocated consumer reports a version other than ${version}" ;;
esac

# The version file the package carries is generated from the header by CMake, so this
# catches a package built from a header whose number CMake never read.
grep -q "PACKAGE_VERSION \"${version}\"" "${package_root}/lib/cmake/tinyrpc/tinyrpcConfigVersion.cmake" ||
    fail "tinyrpcConfigVersion.cmake does not report ${version}"

# The default package carries the core archive and nothing else. A second archive would
# mean the recipe quietly turned a component on, and a consumer linking it would get a
# binary whose ABI its settings never agreed to; a missing one would mean the package is
# still header-only while the recipe says otherwise, which shows up as undefined symbols in
# the consumer the recipe was supposed to have proven.
libraries="$(find "${package_root}" \( -name '*.a' -o -name '*.so' -o -name '*.so.*' -o -name '*.dylib' \) -print |
    sed "s|^${package_root}/||" | sort)"
if [ "${libraries}" != "lib/libtinyrpc.a" ]; then
    fail "a core-only package must carry exactly lib/libtinyrpc.a, found:"$'\n'"${libraries:-<nothing>}"
fi

echo "check_conan: tinyrpc/${version} packages, installs and compresses"

# The components are a package shape of their own, and the recipe reaches them through
# options. Compression is the one built here: TLS is the same path through the same code,
# but it costs a full OpenSSL build that the `tls` job and check_components.sh already pay
# for, and a gate that duplicates a ten-minute build to re-test the same recipe lines is a
# gate people start skipping.
echo "check_conan: creating tinyrpc/${version} with compression=True"
"${conan}" create "${root}" --build=missing -o "tinyrpc/*:compression=True"

component_consumer="${work}/consumer-components"
mkdir -p "${component_consumer}"
cat > "${component_consumer}/conanfile.txt" <<EOF
[requires]
tinyrpc/${version}

[options]
tinyrpc/*:compression=True

[generators]
CMakeDeps
CMakeToolchain
EOF

cat > "${component_consumer}/CMakeLists.txt" <<'CMAKE'
cmake_minimum_required(VERSION 3.20)
project(component_consumer LANGUAGES CXX)

# The component target, not just the archive: a package that carries `libtinyrpc_compress.a`
# but never names `tinyrpc::compress` is one a consumer cannot link what it asked for. The
# CMake gates ask for it through `COMPONENTS`, which is the project's own config file; here
# the target name is the assertion, because Conan generates the config file and the question
# this check answers is whether the recipe describes the same components.
find_package(tinyrpc CONFIG REQUIRED)
if(NOT TARGET tinyrpc::compress)
    message(FATAL_ERROR "the Conan package does not offer tinyrpc::compress")
endif()

add_executable(consumer main.cpp)
target_link_libraries(consumer PRIVATE tinyrpc::tinyrpc tinyrpc::compress)
CMAKE

cat > "${component_consumer}/main.cpp" <<'CPP'
#include <tinyrpc/tinyrpc.hpp>

#include <cstddef>
#include <cstdio>
#include <string>

int main() {
    std::string payload(4096, 'x');
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<char>('a' + (i % 26));
    }
    const tinyrpc::BufferView view(payload.data(), payload.size());
    for (const auto& provider : tinyrpc::compress::providers()) {
        auto compressor = tinyrpc::compress::make_compressor(provider.name, provider.level_min);
        if (!compressor) {
            std::fprintf(stderr, "%s missing\n", std::string(provider.name).c_str());
            return 1;
        }
        tinyrpc::Buffer packed;
        if (!compressor->compress(view, packed)) {
            return 2;
        }
        tinyrpc::Buffer restored;
        if (!compressor->decompress(packed.view(), payload.size(), restored)) {
            return 3;
        }
        if (restored.size() != payload.size()) {
            return 4;
        }
    }
    std::printf("tinyrpc %s with %zu compressors\n", TINYRPC_VERSION_STRING,
                tinyrpc::compress::providers().size());
    return 0;
}
CPP

"${conan}" install "${component_consumer}" --output-folder="${component_consumer}/build" --build=missing
cmake -S "${component_consumer}" -B "${component_consumer}/build" \
    -DCMAKE_TOOLCHAIN_FILE="${component_consumer}/build/conan_toolchain.cmake" \
    -DCMAKE_PREFIX_PATH="${component_consumer}/build" \
    -DCMAKE_BUILD_TYPE=Release
cmake --build "${component_consumer}/build" -j "$(nproc 2>/dev/null || echo 2)"
component_output="$("${component_consumer}/build/consumer")"
echo "check_conan: component consumer says: ${component_output}"
case "${component_output}" in
    *"3 compressors"*) ;;
    *) fail "the component consumer did not see every compressor: ${component_output}" ;;
esac

echo "check_conan: tinyrpc/${version} carries its components when asked"
