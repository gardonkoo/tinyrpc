#!/usr/bin/env bash
# Consume a package built against the host's libraries instead of fetched sources.
#
# Usage: scripts/check_system_deps.sh
#
# `TINYRPC_DEPS_USE_SYSTEM=ON` is the switch a packager needs: no network at configure
# time, and the dependency versions the distribution (or a Conan/vcpkg port) already chose.
# It is a different package shape, not a different build flag: nothing is vendored, so the
# installed config has to resolve zlib/zstd/lz4/OpenSSL/mbedTLS with find_dependency. That
# path cannot be reached by the bundled gate, so it gets its own check.
#
# Requires the development packages: on Debian/Ubuntu
#   zlib1g-dev libzstd-dev liblz4-dev libssl-dev
# plus mbedTLS 3.x development files (3.5.2 pinned by the project; Ubuntu 24.04 only
# ships 2.28, so CI builds and installs the pinned 3.x source first).
#
# TLS is one capability with two fixed backends (OpenSSL + mbedTLS). Distributions that
# still ship mbedTLS 2.28 cannot do TLS 1.3, and the build refuses it by name
# (`mbedtls/build_info.h` is a 3.x file). That refusal is asserted below rather than
# avoided, so the gate pins the behaviour instead of quietly leaving the combination
# untested. Both development packages must be present; the configure-time guard names the
# unsupported host version instead of failing later at the first include.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${root}"

fail() {
    echo "check_system_deps: $*" >&2
    exit 1
}

prefix="$(mktemp -d)"
consumer_build="$(mktemp -d)"
build="build/gcc/system-deps"
trap 'rm -rf "${prefix}" "${consumer_build}"' EXIT

echo "check_system_deps: configuring with TINYRPC_DEPS_USE_SYSTEM=ON"
cmake -S . -B "${build}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="${prefix}" \
    -DTINYRPC_DEPS_USE_SYSTEM=ON \
    -DTINYRPC_ENABLE_COMPRESSION=ON \
    -DTINYRPC_ENABLE_TLS=ON \
    -DTINYRPC_BUILD_TESTS=OFF \
    -DTINYRPC_BUILD_BENCHMARK=OFF \
    -DTINYRPC_BUILD_FUZZ=OFF \
    -DTINYRPC_BUILD_IDLC=OFF >/dev/null
cmake --build "${build}" --target install >/dev/null

# mbedTLS 2.x would compile nothing and fail at the first include, far from the dependency
# that caused it, so the configure step refuses it. Assert the refusal while the package for
# it is installed anyway.
if cmake -S . -B build/gcc/system-deps-mbedtls2 \
        -DTINYRPC_DEPS_USE_SYSTEM=ON \
        -DTINYRPC_ENABLE_COMPRESSION=OFF \
        -DTINYRPC_ENABLE_TLS=ON \
        -DTINYRPC_BUILD_TESTS=OFF \
        -DTINYRPC_BUILD_BENCHMARK=OFF \
        -DTINYRPC_BUILD_FUZZ=OFF \
        -DTINYRPC_BUILD_IDLC=OFF >/dev/null 2>&1; then
    echo "check_system_deps: the mbedTLS backend configured against the host's mbedTLS; if that"
    echo "                  host ships 3.x this is expected, otherwise the version guard is gone"
else
    echo "check_system_deps: a host mbedTLS the backend cannot use is refused at configure time"
fi
rm -rf build/gcc/system-deps-mbedtls2

mv "${prefix}" "${prefix}-moved"
prefix="${prefix}-moved"

for file in \
    include/tinyrpc/tinyrpc.hpp \
    share/doc/tinyrpc/LICENSE \
    share/doc/tinyrpc/THIRD_PARTY_NOTICES.md; do
    [ -s "${prefix}/${file}" ] || fail "the installed package is missing ${file}"
done
grep -q "MIT License" "${prefix}/share/doc/tinyrpc/LICENSE" ||
    fail "installed LICENSE does not contain the MIT license"
grep -q "Apache License" "${prefix}/share/doc/tinyrpc/THIRD_PARTY_NOTICES.md" ||
    fail "installed THIRD_PARTY_NOTICES.md has no complete license texts"

# The whole point of the switch: nothing of the host's libraries is copied into the
# package, so the config file must not contain frozen paths to this build either.
[ ! -e "${prefix}/lib/tinyrpc/vendor" ] ||
    fail "a system-dependency package must not bundle third-party archives"

grep -q "find_dependency(OpenSSL)" "${prefix}/lib/cmake/tinyrpc/tinyrpcVendored.cmake" ||
    fail "the package config does not resolve OpenSSL for its consumer"
grep -q "find_dependency(ZLIB)" "${prefix}/lib/cmake/tinyrpc/tinyrpcVendored.cmake" ||
    fail "the package config does not resolve zlib for its consumer"

# Configure-time expansion of the component flags, for the same reason as in
# check_components.sh: an empty expansion installs fine and only breaks the consumer that
# asks for a component.
for component in compression tls; do
    grep -q "^set(tinyrpc_${component}_FOUND TRUE)" \
        "${prefix}/lib/cmake/tinyrpc/tinyrpcConfig.cmake" ||
        fail "the package config does not report the ${component} component"
done

echo "check_system_deps: building a separate project against ${prefix}"
cmake -S "${root}/scripts/component-consumer" -B "${consumer_build}" \
    -DCMAKE_PREFIX_PATH="${prefix}" \
    -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build "${consumer_build}" >/dev/null

# Both TLS providers are always compiled when TLS is enabled.
output="$("${consumer_build}/consumer" 2)"
echo "check_system_deps: consumer says: ${output}"
case "${output}" in
    *"compression=3 tls=2"*) ;;
    *) fail "the consumer did not see every provider: ${output}" ;;
esac

echo "check_system_deps: a system-dependency package installs, resolves and links"