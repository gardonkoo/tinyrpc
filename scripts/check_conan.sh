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

# The defaults are the CMake defaults: a compiled core with compression and TLS on. The
# recipe itself is cheap to inspect; building the full default package is covered by the
# combination matrix in CI.
defaults="$("${conan}" inspect "${root}")"
printf '%s\n' "${defaults}" | grep -q 'header-only: False' ||
    fail "default header-only option is not False"
printf '%s\n' "${defaults}" | grep -q 'compression: True' ||
    fail "default compression option is not True"
printf '%s\n' "${defaults}" | grep -q 'tls: True' ||
    fail "default tls option is not True"

prepare_consumer() {
    local consumer="$1"
    shift
    mkdir -p "${consumer}"
    cp "${consumer_src}/CMakeLists.txt" "${consumer_src}/main.cpp" "${consumer}/"
    {
        printf '[requires]\ntinyrpc/%s\n\n[options]\n' "${version}"
        for option in "$@"; do
            printf '%s\n' "${option}"
        done
        printf '\n[generators]\nCMakeDeps\nCMakeToolchain\n'
    } > "${consumer}/conanfile.txt"
}

package_root_for_build() {
    local build_dir="$1"
    local data_file
    # `<Pkg>_DIR` in the consumer's cache is the directory the config file was found in —
    # the generators folder here, not the package — so the package location is taken from
    # the data file CMakeDeps writes, which names the package folder directly. Parsing
    # Conan's own cache layout instead would break on the next Conan release; this file is
    # part of the CMakeDeps contract.
    data_file="$(find "${build_dir}" -name 'tinyrpc-*-data.cmake' -print -quit)"
    [ -n "${data_file}" ] || fail "no CMakeDeps data file for tinyrpc under ${build_dir}"
    sed -n 's/^set(tinyrpc_PACKAGE_FOLDER_[A-Z]* "\(.*\)")$/\1/p' "${data_file}" | head -n 1
}

run_consumer() {
    local consumer="$1"
    local build_dir="$2"
    local expect_header_only="$3"
    local use_conan_toolchain="$4"
    local prefix_value="$5"
    local output

    if [ "${use_conan_toolchain}" = "1" ]; then
        echo "check_conan: building the consumer at ${build_dir}"
        cmake -S "${consumer}" -B "${build_dir}" \
            -DCMAKE_TOOLCHAIN_FILE="${build_dir}/conan_toolchain.cmake" \
            -DCMAKE_PREFIX_PATH="${build_dir}" \
            -DCMAKE_BUILD_TYPE=Release \
            -DTINYRPC_EXPECTED_VERSION="${version}" \
            -DTINYRPC_EXPECT_HEADER_ONLY="${expect_header_only}" >/dev/null
    else
        echo "check_conan: consuming the relocated package at ${build_dir}"
        cmake -S "${consumer}" -B "${build_dir}" \
            -DCMAKE_PREFIX_PATH="${prefix_value}" \
            -DCMAKE_BUILD_TYPE=Release \
            -DTINYRPC_EXPECTED_VERSION="${version}" \
            -DTINYRPC_EXPECT_HEADER_ONLY="${expect_header_only}" >/dev/null
    fi
    cmake --build "${build_dir}" -j "$(nproc 2>/dev/null || echo 2)" >/dev/null
    output="$("${build_dir}/consumer")"
    echo "check_conan: consumer says: ${output}"
    case "${output}" in
        *"${version}"*) ;;
        *) fail "the consumer reports a version other than ${version}" ;;
    esac
}

check_package_common() {
    local package_root="$1"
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
    grep -q "PACKAGE_VERSION \"${version}\"" "${package_root}/lib/cmake/tinyrpc/tinyrpcConfigVersion.cmake" ||
        fail "tinyrpcConfigVersion.cmake does not report ${version}"
}

package_libraries() {
    local package_root="$1"
    find "${package_root}" \( -name '*.a' -o -name '*.so' -o -name '*.so.*' -o -name '*.dylib' -o -name '*.lib' \) -print |
        sed "s|^${package_root}/||" | sort
}

assert_libraries() {
    local package_root="$1"
    local expected="$2"
    local libraries
    libraries="$(package_libraries "${package_root}")"
    if [ "${libraries}" != "${expected}" ]; then
        fail "unexpected package archives, expected:"$'\n'"${expected:-<none>}"$'\n'"found:"$'\n'"${libraries:-<none>}"
    fi
}

# 1. Core-only compiled package: one archive and no components.
echo "check_conan: creating tinyrpc/${version} core-only"
"${conan}" create "${root}" --build=missing \
    -o "tinyrpc/*:header-only=False" \
    -o "tinyrpc/*:compression=False" \
    -o "tinyrpc/*:tls=False"

consumer="${work}/consumer-core"
prepare_consumer "${consumer}" \
    "tinyrpc/*:header-only=False" \
    "tinyrpc/*:compression=False" \
    "tinyrpc/*:tls=False"
"${conan}" install "${consumer}" --output-folder="${consumer}/build" --build=missing
run_consumer "${consumer}" "${consumer}/build" OFF 1 ""
package_root="$(package_root_for_build "${consumer}/build")"
[ -n "${package_root}" ] || fail "could not locate the core package folder"
check_package_common "${package_root}"
assert_libraries "${package_root}" "lib/libtinyrpc.a"

relocated="${work}/tinyrpc-core-relocated"
cp -a "${package_root}" "${relocated}"
run_consumer "${consumer}" "${work}/consumer-core-relocated" OFF 0 "${relocated}"

echo "check_conan: tinyrpc/${version} core-only packages and installs"

# 2. Pure header-only package: no archive, but the INTERFACE target propagates the
# inline-core definition through both CMakeDeps and the installed CMake config.
echo "check_conan: creating tinyrpc/${version} header-only"
"${conan}" create "${root}" --build=missing \
    -o "tinyrpc/*:header-only=True" \
    -o "tinyrpc/*:compression=False" \
    -o "tinyrpc/*:tls=False"

# The settings are cleared for a pure header-only binary, so the Debug configure below
# resolves to the same package id and reuses the package that was just created.
debug_output="$("${conan}" create "${root}" --build=missing -s build_type=Debug \
    -o "tinyrpc/*:header-only=True" \
    -o "tinyrpc/*:compression=False" \
    -o "tinyrpc/*:tls=False" 2>&1)"
case "${debug_output}" in
    *"Already installed"*) ;;
    *) fail "pure header-only package id changed across build_type" ;;
esac

consumer="${work}/consumer-header-only"
prepare_consumer "${consumer}" \
    "tinyrpc/*:header-only=True" \
    "tinyrpc/*:compression=False" \
    "tinyrpc/*:tls=False"
"${conan}" install "${consumer}" --output-folder="${consumer}/build" --build=missing
run_consumer "${consumer}" "${consumer}/build" ON 1 ""
package_root="$(package_root_for_build "${consumer}/build")"
[ -n "${package_root}" ] || fail "could not locate the header-only package folder"
check_package_common "${package_root}"
assert_libraries "${package_root}" ""
grep -q "TINYRPC_HEADER_ONLY=1" "${package_root}/lib/cmake/tinyrpc/tinyrpcTargets.cmake" ||
    fail "header-only CMake target does not carry TINYRPC_HEADER_ONLY=1"

relocated="${work}/tinyrpc-header-only-relocated"
cp -a "${package_root}" "${relocated}"
run_consumer "${consumer}" "${work}/consumer-header-only-relocated" ON 0 "${relocated}"

echo "check_conan: tinyrpc/${version} header-only packages and installs"

# 3. Component package. Compression is the cheap path that still exercises the component
# target shape; TLS uses the same recipe path and is covered by the CI combination matrix.
echo "check_conan: creating tinyrpc/${version} with compression=True, tls=False"
"${conan}" create "${root}" --build=missing \
    -o "tinyrpc/*:header-only=False" \
    -o "tinyrpc/*:compression=True" \
    -o "tinyrpc/*:tls=False"

component_consumer="${work}/consumer-components"
prepare_consumer "${component_consumer}" \
    "tinyrpc/*:header-only=False" \
    "tinyrpc/*:compression=True" \
    "tinyrpc/*:tls=False"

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
target_compile_features(consumer PRIVATE cxx_std_17)
target_compile_definitions(consumer PRIVATE TINYRPC_EXPECTED_VERSION="${TINYRPC_EXPECTED_VERSION}")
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
    -DCMAKE_BUILD_TYPE=Release \
    -DTINYRPC_EXPECTED_VERSION="${version}" >/dev/null
cmake --build "${component_consumer}/build" -j "$(nproc 2>/dev/null || echo 2)" >/dev/null
component_output="$("${component_consumer}/build/consumer")"
echo "check_conan: component consumer says: ${component_output}"
case "${component_output}" in
    *"3 compressors"*) ;;
    *) fail "the component consumer did not see every compressor: ${component_output}" ;;
esac

echo "check_conan: tinyrpc/${version} carries its components when asked"