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
[ -f "${package_root}/lib/cmake/tinyrpc/tinyrpcConfig.cmake" ] || fail "no CMake config in ${package_root}"
[ -f "${package_root}/licenses/LICENSE" ] || fail "no license in ${package_root}"

# The version file the package carries is generated from the header by CMake, so this
# catches a package built from a header whose number CMake never read.
grep -q "PACKAGE_VERSION \"${version}\"" "${package_root}/lib/cmake/tinyrpc/tinyrpcConfigVersion.cmake" ||
    fail "tinyrpcConfigVersion.cmake does not report ${version}"

# This is a header-only package. An archive in it would mean the recipe quietly built
# something else, and a consumer linking that would get a binary its settings do not match.
libraries="$(find "${package_root}" \( -name '*.a' -o -name '*.so' -o -name '*.so.*' -o -name '*.dylib' \) -print)"
if [ -n "${libraries}" ]; then
    fail "header-only package carries libraries:"$'\n'"${libraries}"
fi

echo "check_conan: tinyrpc/${version} packages, installs and compiles"
