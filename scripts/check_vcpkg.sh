#!/usr/bin/env bash
# Install the overlay port with vcpkg and consume its components from another project.
#
# Usage: scripts/check_vcpkg.sh <vcpkg-root>
#
# This is the gate for the vcpkg delivery shape: the overlay port maps the
# compression and tls features onto vcpkg's own zlib/zstd/lz4/OpenSSL/mbedTLS and
# installs a package whose exported component targets a separate CMake project can
# find and link. The package is installed into a throwaway prefix so the check does
# not leave a cache behind in the caller's vcpkg tree.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
header="${root}/include/tinyrpc/version.hpp"

fail() {
    echo "check_vcpkg: $*" >&2
    exit 1
}

vcpkg_root="${1:-${VCPKG_ROOT:-}}"
[ -n "${vcpkg_root}" ] || { echo "usage: scripts/check_vcpkg.sh <vcpkg-root>" >&2; exit 2; }
vcpkg="${vcpkg_root}/vcpkg"
[ -x "${vcpkg}" ] || fail "${vcpkg} is not executable; run bootstrap-vcpkg.sh first"
[ -f "${vcpkg_root}/scripts/buildsystems/vcpkg.cmake" ] ||
    fail "${vcpkg_root} is not a vcpkg checkout"
[ -f "${root}/vcpkg/ports/tinyrpc/vcpkg.json" ] || fail "missing vcpkg overlay port"
[ -f "${root}/scripts/component-consumer/CMakeLists.txt" ] || fail "missing component consumer"
[ -f "${header}" ] || fail "missing ${header}"

version="$(sed -n 's/^#define TINYRPC_VERSION_MAJOR \([0-9][0-9]*\)$/\1/p' "${header}").$(sed -n 's/^#define TINYRPC_VERSION_MINOR \([0-9][0-9]*\)$/\1/p' "${header}").$(sed -n 's/^#define TINYRPC_VERSION_PATCH \([0-9][0-9]*\)$/\1/p' "${header}")"
case "${version}" in
    [0-9]*.[0-9]*.[0-9]*) ;;
    *) fail "could not read a version out of ${header}" ;;
esac

triplet="${VCPKG_TARGET_TRIPLET:-x64-linux}"
work="$(mktemp -d)"
cleanup() { rm -rf "${work}"; }
trap cleanup EXIT
installed="${work}/installed"
consumer_build="${work}/consumer-build"

echo "check_vcpkg: vcpkg $("${vcpkg}" version)"
echo "check_vcpkg: version ${version}, triplet ${triplet}"

# Classic mode, from an empty directory: the overlay port itself is the only manifest
# in play, and `--x-install-root` keeps its output inside this temporary tree.
echo "check_vcpkg: installing tinyrpc[compression,tls]"
(
    cd "${work}"
    "${vcpkg}" install "tinyrpc[compression,tls]" \
        --overlay-ports="${root}/vcpkg/ports" \
        --triplet "${triplet}" \
        --x-install-root="${installed}"
)

prefix="${installed}/${triplet}"
[ -f "${prefix}/include/tinyrpc/tinyrpc.hpp" ] ||
    fail "the vcpkg package does not carry the public umbrella header"
[ -f "${prefix}/include/tinyrpc/version.hpp" ] ||
    fail "the vcpkg package does not carry tinyrpc headers"
[ -f "${prefix}/share/tinyrpc/tinyrpcConfig.cmake" ] ||
    fail "tinyrpcConfig.cmake is missing from the vcpkg package"
[ -f "${prefix}/share/tinyrpc/tinyrpcConfigVersion.cmake" ] ||
    fail "tinyrpcConfigVersion.cmake is missing from the vcpkg package"
grep -q "PACKAGE_VERSION \"${version}\"" "${prefix}/share/tinyrpc/tinyrpcConfigVersion.cmake" ||
    fail "the vcpkg package reports a version other than ${version}"
[ -f "${prefix}/share/tinyrpc/tinyrpcVendored.cmake" ] ||
    fail "the vcpkg package does not resolve its component dependencies through vcpkg"
[ -s "${prefix}/share/tinyrpc/copyright" ] ||
    fail "vcpkg_install_copyright produced no share/tinyrpc/copyright"
grep -q "MIT License" "${prefix}/share/tinyrpc/copyright" ||
    fail "the vcpkg copyright file does not contain LICENSE"
grep -q "Third-party notices" "${prefix}/share/tinyrpc/copyright" ||
    fail "the vcpkg copyright file does not contain THIRD_PARTY_NOTICES.md"
grep -q "Apache License" "${prefix}/share/tinyrpc/copyright" ||
    fail "the vcpkg copyright file does not contain complete third-party license texts"
for file in share/doc/tinyrpc/LICENSE share/doc/tinyrpc/THIRD_PARTY_NOTICES.md; do
    [ -s "${prefix}/${file}" ] || fail "the vcpkg package is missing ${file}"
done

# Move the installed tree before consuming it: the export files must not bake in the
# original temp prefix.
mv "${installed}" "${installed}-moved"
installed="${installed}-moved"
prefix="${installed}/${triplet}"

echo "check_vcpkg: building a separate project against moved prefix ${prefix}"
cmake -S "${root}/scripts/component-consumer" -B "${consumer_build}" \
    -DCMAKE_TOOLCHAIN_FILE="${vcpkg_root}/scripts/buildsystems/vcpkg.cmake" \
    -DVCPKG_INSTALLED_DIR="${installed}" \
    -DVCPKG_TARGET_TRIPLET="${triplet}" \
    -DVCPKG_MANIFEST_MODE=OFF \
    -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build "${consumer_build}" -j "$(nproc 2>/dev/null || echo 2)" >/dev/null

output="$("${consumer_build}/consumer")"
echo "check_vcpkg: consumer says: ${output}"
case "${output}" in
    *"compression=3 tls=2"*) ;;
    *) fail "the vcpkg consumer did not see every provider: ${output}" ;;
esac

echo "check_vcpkg: tinyrpc/${version} installs and consumes through vcpkg"
