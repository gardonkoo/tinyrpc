#!/usr/bin/env bash
# Check that hand-maintained packaging metadata stays aligned with the single
# version/platform declarations:
#
#   * include/tinyrpc/version.hpp defines the release version;
#   * cmake/support_matrix.json defines the supported platform/feature matrix;
#   * vcpkg/ports/tinyrpc/vcpkg.json carries the same version and a platform
#     expression compatible with the matrix;
#   * conanfile.py reads the matrix rather than carrying its own copy.
#
# The check is deliberately text-only so it runs in the lightweight CI `version`
# job without installing Python, jq or any packaging tool.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
header="${root}/include/tinyrpc/version.hpp"
matrix="${root}/cmake/support_matrix.json"
port_manifest="${root}/vcpkg/ports/tinyrpc/vcpkg.json"
conan_recipe="${root}/conanfile.py"
manifest="${root}/cmake/headers.txt"

fail() {
    echo "check_packaging_metadata: $*" >&2
    exit 1
}

[ -f "${header}" ] || fail "missing ${header}"
[ -f "${matrix}" ] || fail "missing ${matrix}"
[ -f "${port_manifest}" ] || fail "missing ${port_manifest}"
[ -f "${conan_recipe}" ] || fail "missing ${conan_recipe}"
[ -f "${manifest}" ] || fail "missing ${manifest}"

major="$(sed -n 's/^#define TINYRPC_VERSION_MAJOR \([0-9][0-9]*\)$/\1/p' "${header}")"
minor="$(sed -n 's/^#define TINYRPC_VERSION_MINOR \([0-9][0-9]*\)$/\1/p' "${header}")"
patch="$(sed -n 's/^#define TINYRPC_VERSION_PATCH \([0-9][0-9]*\)$/\1/p' "${header}")"
version="${major}.${minor}.${patch}"
case "${version}" in
    [0-9]*.[0-9]*.[0-9]*) ;;
    *) fail "could not read a version from ${header}" ;;
esac

port_version="$(sed -n 's/^[[:space:]]*"version"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "${port_manifest}" | head -n 1)"
[ -n "${port_version}" ] || fail "${port_manifest} has no version field"
if [ "${port_version}" != "${version}" ]; then
    fail "vcpkg.json version ${port_version} disagrees with version.hpp ${version}"
fi

grep -q '"description".*compiled core' "${port_manifest}" ||
    fail "${port_manifest} description does not mention the compiled core"
grep -q '"supports"[[:space:]]*:[[:space:]]*"[^"]*linux' "${port_manifest}" ||
    fail "${port_manifest} no longer supports Linux"
grep -q '"supports"[[:space:]]*:[[:space:]]*"[^"]*osx' "${port_manifest}" ||
    fail "${port_manifest} no longer supports macOS"

grep -q 'cmake/support_matrix.json' "${conan_recipe}" ||
    fail "conanfile.py no longer reads the shared support matrix"
grep -q 'support_matrix.json' "${root}/CMakeLists.txt" ||
    fail "CMakeLists.txt no longer reads the shared support matrix"

for platform in Linux Darwin CYGWIN Windows; do
    grep -q "\"${platform}\"" "${matrix}" ||
        fail "support_matrix.json has no ${platform} entry"
done
grep -q '"CYGWIN".*"core": true.*"compression": false.*"tls": false' "${matrix}" ||
    fail "support_matrix.json must declare Cygwin as core-only"
grep -q '"Windows".*"core": true.*"compression": false.*"tls": false' "${matrix}" ||
    fail "support_matrix.json must declare Windows as core-only"
grep -q '"Linux".*"core": true.*"compression": true.*"tls": true' "${matrix}" ||
    fail "support_matrix.json must declare Linux with compression and TLS"

grep -q '^public tinyrpc/tinyrpc.hpp$' "${manifest}" ||
    fail "cmake/headers.txt must advertise tinyrpc/tinyrpc.hpp as public"

umbrella="${root}/include/tinyrpc/tinyrpc.hpp"
[ -f "${umbrella}" ] || fail "missing ${umbrella}"
while read -r visibility header; do
    [ -n "${visibility:-}" ] || continue
    case "${visibility}" in
        \#*) continue ;;
        public)
            if [ "${header}" != "tinyrpc/tinyrpc.hpp" ]; then
                grep -q "^#include \"${header}\"$" "${umbrella}" ||
                    fail "tinyrpc.hpp misses public header ${header}"
            fi
            ;;
        internal)
            grep -q "^#include \"${header}\"$" "${umbrella}" &&
                fail "tinyrpc.hpp includes internal header ${header}"
            ;;
        *) fail "malformed manifest line: ${visibility} ${header}" ;;
    esac
done < "${manifest}"

# The notices must name the same pinned dependency versions that Dependencies.cmake
# fetches, and the mandatory OpenSSL/mbedTLS downloads must keep non-empty checksums.
notices="${root}/THIRD_PARTY_NOTICES.md"
dependencies="${root}/cmake/Dependencies.cmake"
[ -f "${notices}" ] || fail "missing ${notices}"
[ -f "${dependencies}" ] || fail "missing ${dependencies}"
for pair in \
    "TINYRPC_GOOGLETEST_VERSION:GoogleTest" \
    "TINYRPC_BENCHMARK_VERSION:Google Benchmark" \
    "TINYRPC_ZSTD_VERSION:zstd" \
    "TINYRPC_ZLIB_VERSION:zlib" \
    "TINYRPC_LZ4_VERSION:lz4" \
    "TINYRPC_OPENSSL_VERSION:OpenSSL" \
    "TINYRPC_MBEDTLS_VERSION:mbedTLS"; do
    var="${pair%%:*}"
    component="${pair##*:}"
    dep_version="$(sed -n "s/^set(${var} \"\\([^\"]*\\)\".*/\\1/p" "${dependencies}" | head -n 1)"
    [ -n "${dep_version}" ] || fail "${dependencies} does not define ${var}"
    grep -q "| ${component} |.*${dep_version}" "${notices}" ||
        fail "${notices} does not name ${component} ${dep_version}"
done
for var in TINYRPC_OPENSSL_SHA256 TINYRPC_MBEDTLS_SHA256; do
    value="$(awk -v var="${var}" '
        $0 ~ "^set\\(" var "$" {getline; gsub(/[" ]/, ""); print; exit}
    ' "${dependencies}")"
    case "${value}" in
        [0-9a-f]*[0-9a-f]) ;;
        *) fail "${dependencies} must pin a non-empty ${var} SHA256" ;;
    esac
done

echo "check_packaging_metadata: vcpkg/Conan/CMake metadata agree on ${version} and the support matrix"