#!/usr/bin/env bash
# Install the overlay port with vcpkg and consume it from separate projects.
#
# Usage: scripts/check_vcpkg.sh <vcpkg-root>
#
# This is the gate for the vcpkg delivery shape:
#
#   * a default `tinyrpc` install brings compression and TLS by default and a
#     separate project can find and link the exported component targets;
#   * a manifest that disables default features and enables only `header-only`
#     carries the headers and config files, ships no library archives, exports
#     TINYRPC_HEADER_ONLY=1, and still compiles and links after the prefix moves.
#
# Both packages are installed into throwaway prefixes so the check does not leave a
# cache behind in the caller's vcpkg tree.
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
[ -f "${root}/scripts/conan-consumer/CMakeLists.txt" ] || fail "missing header-only consumer"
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

echo "check_vcpkg: vcpkg $("${vcpkg}" version)"
echo "check_vcpkg: version ${version}, triplet ${triplet}"

# Common layout checks shared by the compiled and header-only packages.
check_package_layout() {
    local prefix="$1"
    local mode="$2"

    [ -f "${prefix}/include/tinyrpc/tinyrpc.hpp" ] ||
        fail "${mode}: the vcpkg package does not carry the public umbrella header"
    [ -f "${prefix}/include/tinyrpc/version.hpp" ] ||
        fail "${mode}: the vcpkg package does not carry tinyrpc headers"
    [ -f "${prefix}/share/tinyrpc/tinyrpcConfig.cmake" ] ||
        fail "${mode}: tinyrpcConfig.cmake is missing from the vcpkg package"
    [ -f "${prefix}/share/tinyrpc/tinyrpcConfigVersion.cmake" ] ||
        fail "${mode}: tinyrpcConfigVersion.cmake is missing from the vcpkg package"
    grep -q "PACKAGE_VERSION \"${version}\"" "${prefix}/share/tinyrpc/tinyrpcConfigVersion.cmake" ||
        fail "${mode}: the vcpkg package reports a version other than ${version}"
    [ -s "${prefix}/share/tinyrpc/copyright" ] ||
        fail "${mode}: vcpkg_install_copyright produced no share/tinyrpc/copyright"
    grep -q "MIT License" "${prefix}/share/tinyrpc/copyright" ||
        fail "${mode}: the vcpkg copyright file does not contain LICENSE"
    grep -q "Third-party notices" "${prefix}/share/tinyrpc/copyright" ||
        fail "${mode}: the vcpkg copyright file does not contain THIRD_PARTY_NOTICES.md"
    grep -q "Apache License" "${prefix}/share/tinyrpc/copyright" ||
        fail "${mode}: the vcpkg copyright file does not contain complete third-party license texts"
    for file in share/doc/tinyrpc/LICENSE share/doc/tinyrpc/THIRD_PARTY_NOTICES.md; do
        [ -s "${prefix}/${file}" ] || fail "${mode}: the vcpkg package is missing ${file}"
    done
}

# --- Default package: compiled core with compression and TLS from default features. ---

installed="${work}/installed"
component_build="${work}/component-consumer-build"

# Classic mode, from an empty directory: the overlay port itself is the only manifest
# in play, and `--x-install-root` keeps its output inside this temporary tree.
echo "check_vcpkg: installing tinyrpc with default features (compression, tls)"
(
    cd "${work}"
    "${vcpkg}" install "tinyrpc" \
        --overlay-ports="${root}/vcpkg/ports" \
        --triplet "${triplet}" \
        --x-install-root="${installed}"
)

prefix="${installed}/${triplet}"
check_package_layout "${prefix}" "default package"
[ -f "${prefix}/share/tinyrpc/tinyrpcVendored.cmake" ] ||
    fail "the vcpkg package does not resolve its component dependencies through vcpkg"

# Move the installed tree before consuming it: the export files must not bake in the
# original temp prefix.
mv "${installed}" "${installed}-moved"
installed="${installed}-moved"
prefix="${installed}/${triplet}"

echo "check_vcpkg: building a separate component consumer against moved prefix ${prefix}"
cmake -S "${root}/scripts/component-consumer" -B "${component_build}" \
    -DCMAKE_TOOLCHAIN_FILE="${vcpkg_root}/scripts/buildsystems/vcpkg.cmake" \
    -DVCPKG_INSTALLED_DIR="${installed}" \
    -DVCPKG_TARGET_TRIPLET="${triplet}" \
    -DVCPKG_MANIFEST_MODE=OFF \
    -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build "${component_build}" -j "$(nproc 2>/dev/null || echo 2)" >/dev/null

output="$("${component_build}/consumer")"
echo "check_vcpkg: component consumer says: ${output}"
case "${output}" in
    *"compression=3 tls=2"*) ;;
    *) fail "the vcpkg consumer did not see every default provider: ${output}" ;;
esac

# --- Pure header-only package: no default features, only header-only. ---

manifest_project="${work}/header-only-manifest"
header_installed="${work}/header-installed"
header_build="${work}/header-only-consumer-build"
mkdir -p "${manifest_project}"

cat > "${manifest_project}/vcpkg.json" <<'EOF'
{
  "name": "tinyrpc-header-only-check",
  "version-string": "0.0.0",
  "dependencies": [
    {
      "name": "tinyrpc",
      "default-features": false,
      "features": [
        "header-only"
      ]
    }
  ]
}
EOF

echo "check_vcpkg: installing tinyrpc[header-only] with default features disabled"
(
    cd "${manifest_project}"
    "${vcpkg}" install \
        --overlay-ports="${root}/vcpkg/ports" \
        --triplet "${triplet}" \
        --x-install-root="${header_installed}"
)

header_prefix="${header_installed}/${triplet}"
check_package_layout "${header_prefix}" "header-only package"

if find "${header_prefix}" -type f \
    \( -name '*.a' -o -name '*.lib' -o -name '*.so' -o -name '*.so.*' -o -name '*.dylib' -o -name '*.dll' \) \
    -print -quit | grep -q .; then
    fail "the pure header-only package ships library archives"
fi
[ -f "${header_prefix}/share/tinyrpc/tinyrpcTargets.cmake" ] ||
    fail "header-only package is missing tinyrpcTargets.cmake"
grep -R -q "TINYRPC_HEADER_ONLY=1" "${header_prefix}/share/tinyrpc" ||
    fail "the header-only package target does not export TINYRPC_HEADER_ONLY=1"

mv "${header_installed}" "${header_installed}-moved"
header_installed="${header_installed}-moved"
header_prefix="${header_installed}/${triplet}"

echo "check_vcpkg: building a separate header-only consumer against moved prefix ${header_prefix}"
cmake -S "${root}/scripts/conan-consumer" -B "${header_build}" \
    -DCMAKE_TOOLCHAIN_FILE="${vcpkg_root}/scripts/buildsystems/vcpkg.cmake" \
    -DVCPKG_INSTALLED_DIR="${header_installed}" \
    -DVCPKG_TARGET_TRIPLET="${triplet}" \
    -DVCPKG_MANIFEST_MODE=OFF \
    -DCMAKE_BUILD_TYPE=Release \
    -DTINYRPC_EXPECTED_VERSION="${version}" \
    -DTINYRPC_EXPECT_HEADER_ONLY=ON >/dev/null
cmake --build "${header_build}" -j "$(nproc 2>/dev/null || echo 2)" >/dev/null

header_output="$("${header_build}/consumer")"
echo "check_vcpkg: header-only consumer says: ${header_output}"
case "${header_output}" in
    *"tinyrpc ${version} (expected ${version})"*) ;;
    *) fail "the header-only consumer did not see the expected package: ${header_output}" ;;
esac

echo "check_vcpkg: tinyrpc/${version} default and header-only packages install and consume through vcpkg"