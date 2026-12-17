#!/usr/bin/env bash
# Install an already-configured component build and consume it from another project.
#
# Usage: scripts/check_components.sh <build-dir>
#
# The build directory is an argument because the expensive part of a component build is
# OpenSSL: the `tls` job has already compiled it, and re-configuring here would pay for it
# twice. What this script proves is only about what leaves the tree — the archives, the
# bundled third-party statics, the package config and the component names a stranger's
# `find_package` asks for.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${root}"

build="${1:-}"
[ -n "${build}" ] || { echo "usage: scripts/check_components.sh <build-dir>" >&2; exit 2; }
[ -f "${build}/CMakeCache.txt" ] || { echo "check_components: ${build} is not a configured build tree" >&2; exit 2; }

fail() {
    echo "check_components: $*" >&2
    exit 1
}

prefix="$(mktemp -d)"
consumer_build="$(mktemp -d)"
trap 'rm -rf "${prefix}" "${consumer_build}"' EXIT

echo "check_components: installing ${build} into ${prefix}"
# Reconfiguring rather than a second build tree: the prefix is a configure-time value, and
# everything else stays exactly as the gate that ran the tests configured it.
cmake -S "${root}" -B "${build}" -DCMAKE_INSTALL_PREFIX="${prefix}" >/dev/null
cmake --build "${build}" --target install >/dev/null

# The installed package must not embed the configure-time prefix. Move it before
# consuming it so a path accidentally baked into tinyrpcTargets/Vendored fails here.
mv "${prefix}" "${prefix}-moved"
prefix="${prefix}-moved"

# The files a consumer actually reads. A missing vendored config or archive is the failure
# mode this gate exists for: the component targets would link nothing and the consumer
# would fail with an unresolved reference far from the packaging mistake.
for file in \
    include/tinyrpc/tinyrpc.hpp \
    include/tinyrpc/compress/registry.hpp \
    include/tinyrpc/net/tls/registry.hpp \
    lib/libtinyrpc_compress.a \
    lib/libtinyrpc_tls.a \
    lib/libtinyrpc_tls_openssl.a \
    lib/libtinyrpc_tls_mbedtls.a \
    lib/cmake/tinyrpc/tinyrpcConfig.cmake \
    lib/cmake/tinyrpc/tinyrpcConfigVersion.cmake \
    lib/cmake/tinyrpc/tinyrpcTargets.cmake \
    lib/cmake/tinyrpc/tinyrpcVendored.cmake \
    share/doc/tinyrpc/LICENSE \
    share/doc/tinyrpc/THIRD_PARTY_NOTICES.md; do
    [ -s "${prefix}/${file}" ] || fail "the installed package is missing ${file}"
done
grep -q "MIT License" "${prefix}/share/doc/tinyrpc/LICENSE" ||
    fail "installed LICENSE does not contain the MIT license"
grep -q "Apache License" "${prefix}/share/doc/tinyrpc/THIRD_PARTY_NOTICES.md" ||
    fail "installed THIRD_PARTY_NOTICES.md has no complete license texts"

# One backend archive named explicitly: the second half of the two-backend promise.
[ -f "${prefix}/lib/tinyrpc/vendor/libmbedtls.a" ] || fail "no bundled libmbedtls.a"
# A vendored dependency's headers are allowed to exist, but only here — under the vendor
# directory, where no consumer's include path reaches them.
[ -f "${prefix}/lib/tinyrpc/vendor/include/zstd.h" ] ||
    fail "the vendored zstd headers are not where the install rules put them"

# The backends and the statics they were built against. Named explicitly instead of a glob
# so a rename in the build is a failure here rather than a package that links by luck.
for file in libssl.a libcrypto.a libzstd.a libz.a liblz4.a \
            libmbedtls.a libmbedx509.a libmbedcrypto.a; do
    [ -f "${prefix}/lib/tinyrpc/vendor/${file}" ] || fail "no bundled ${file}"
done

# Third-party headers reaching a consumer's include/ is the leak this package must not have:
# the components hide their libraries behind their own API on purpose, and a shadowed
# zstd.h in a stranger's include path is a support ticket with no obvious cause.
for file in zstd.h zlib.h lz4.h mbedtls/ssl.h openssl/ssl.h; do
    if [ -e "${prefix}/include/${file}" ]; then
        fail "the package leaked ${file} into include/"
    fi
done
for dir in lib/cmake/zstd lib/cmake/mbedtls lib/pkgconfig; do
    if [ -e "${prefix}/${dir}" ]; then
        fail "the package leaked ${dir}/ from a vendored dependency"
    fi
done

# The component flags are expanded at configure time, and a config that expands them to
# nothing still installs, still links a core-only consumer, and only fails the moment
# somebody asks for a component — so assert the values rather than the file's presence.
grep -q '^set(tinyrpc_compression_FOUND TRUE)' "${prefix}/lib/cmake/tinyrpc/tinyrpcConfig.cmake" ||
    fail "the package config does not report the compression component"
grep -q '^set(tinyrpc_tls_FOUND TRUE)' "${prefix}/lib/cmake/tinyrpc/tinyrpcConfig.cmake" ||
    fail "the package config does not report the tls component"

echo "check_components: building a separate project against ${prefix}"
cmake -S "${root}/scripts/component-consumer" -B "${consumer_build}" \
    -DCMAKE_PREFIX_PATH="${prefix}" \
    -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build "${consumer_build}" >/dev/null

output="$("${consumer_build}/consumer")"
echo "check_components: consumer says: ${output}"
case "${output}" in
    *"compression=3 tls=2"*) ;;
    *) fail "the consumer did not see every provider: ${output}" ;;
esac

echo "check_components: find_package(tinyrpc COMPONENTS tls compression) installs and links"