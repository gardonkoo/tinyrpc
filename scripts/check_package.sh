#!/usr/bin/env bash
# Install the project and consume the installed copy the way a user would.
#
# `install(EXPORT tinyrpcTargets)` alone produces a targets file nothing includes:
# `find_package(tinyrpc)` needs a `tinyrpcConfig.cmake` next to it, and that file
# has to re-find the packages the exported target depends on. Both failures are
# invisible to a build inside this tree, so the gate installs into a throwaway
# prefix, moves the prefix to prove relocatability, configures a separate project
# against the moved copy and runs the result. It covers the compiled and header-only
# delivery modes, the component options, the public umbrella header, the notice files
# and the CPack archive channel.
set -eu

cd "$(dirname "${BASH_SOURCE[0]}")/.." || exit 2

root="$(pwd)"
version="$(sed -n 's/^#define TINYRPC_VERSION_MAJOR \([0-9][0-9]*\)$/\1/p' include/tinyrpc/version.hpp).$(sed -n 's/^#define TINYRPC_VERSION_MINOR \([0-9][0-9]*\)$/\1/p' include/tinyrpc/version.hpp).$(sed -n 's/^#define TINYRPC_VERSION_PATCH \([0-9][0-9]*\)$/\1/p' include/tinyrpc/version.hpp)"
jobs="$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 2)"

work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

find_consumer_binary() {
    local build_dir="$1"
    find "${build_dir}" -maxdepth 4 -type f \( -name 'consumer' -o -name 'consumer.exe' \) -print -quit
}

check_config_flag() {
    local prefix="$1"
    local name="$2"
    local expected="$3"
    grep -q "^set(tinyrpc_${name}_FOUND ${expected})$" \
        "${prefix}/lib/cmake/tinyrpc/tinyrpcConfig.cmake" ||
        { echo "package: ${name} flag is not ${expected}" >&2; exit 1; }
}

verify_install() {
    local label="$1"
    local build="$2"
    local header_only="$3"
    local compression="$4"
    local tls="$5"
    local prefix="${work}/${label}-prefix"
    local moved="${work}/${label}-prefix-moved"
    local consumer="${work}/${label}-consumer"
    local build_consumer="${work}/${label}-consumer-build"
    local binary

    echo "package: installing ${label} into ${prefix}"
    cmake -S . -B "${build}" \
        -DCMAKE_BUILD_TYPE=Release \
        -DTINYRPC_BUILD_TESTS=OFF \
        -DTINYRPC_BUILD_IDLC=OFF \
        -DTINYRPC_ENABLE_COMPRESSION="${compression}" \
        -DTINYRPC_ENABLE_TLS="${tls}" \
        -DTINYRPC_HEADER_ONLY="${header_only}" \
        -DCMAKE_INSTALL_PREFIX="${prefix}" >/dev/null
    cmake --build "${build}" --target install -j "${jobs}" >/dev/null

    # The notices are part of the installed package, not just of the repository.
    for file in \
        include/tinyrpc/tinyrpc.hpp \
        share/doc/tinyrpc/LICENSE \
        share/doc/tinyrpc/THIRD_PARTY_NOTICES.md; do
        [ -s "${prefix}/${file}" ] || { echo "package: ${label} missing ${file}" >&2; exit 1; }
    done
    grep -q "MIT License" "${prefix}/share/doc/tinyrpc/LICENSE" ||
        { echo "package: installed LICENSE does not contain the MIT license" >&2; exit 1; }
    grep -q "Apache License" "${prefix}/share/doc/tinyrpc/THIRD_PARTY_NOTICES.md" ||
        { echo "package: installed THIRD_PARTY_NOTICES.md has no complete license texts" >&2; exit 1; }

    check_config_flag "${prefix}" compression "$( [ "${compression}" = ON ] && echo TRUE || echo FALSE )"
    check_config_flag "${prefix}" tls "$( [ "${tls}" = ON ] && echo TRUE || echo FALSE )"

    # The archive produced by CPack must carry the same notices and umbrella header.
    local archive_dir="${work}/${label}-archive"
    cpack --config "${build}/CPackConfig.cmake" -G TGZ -B "${archive_dir}" >/dev/null
    local tarball
    tarball="$(find "${archive_dir}" -maxdepth 1 -name '*.tar.gz' -print -quit)"
    [ -n "${tarball}" ] || { echo "package: CPack produced no archive" >&2; exit 1; }
    for member in \
        "share/doc/tinyrpc/LICENSE" \
        "share/doc/tinyrpc/THIRD_PARTY_NOTICES.md" \
        "include/tinyrpc/tinyrpc.hpp"; do
        tar -tzf "${tarball}" | grep -q "/${member}$" ||
            { echo "package: archive is missing ${member}" >&2; exit 1; }
    done

    # Move the installed tree before consuming it. A path baked into tinyrpcTargets or
    # tinyrpcConfig at configure time is invisible until the prefix moves.
    mv "${prefix}" "${moved}"
    mkdir -p "${consumer}"
    cp "${root}/scripts/conan-consumer/CMakeLists.txt" "${root}/scripts/conan-consumer/main.cpp" "${consumer}/"
    echo "package: building a separate ${label} consumer against moved prefix ${moved}"
    cmake -S "${consumer}" -B "${build_consumer}" \
        -DCMAKE_PREFIX_PATH="${moved}" \
        -DCMAKE_BUILD_TYPE=Release \
        -DTINYRPC_EXPECTED_VERSION="${version}" \
        -DTINYRPC_EXPECT_HEADER_ONLY="${header_only}" \
        -DTINYRPC_EXPECT_COMPRESSION="${compression}" \
        -DTINYRPC_EXPECT_TLS="${tls}" >/dev/null
    cmake --build "${build_consumer}" --config Release -j "${jobs}" >/dev/null
    binary="$(find_consumer_binary "${build_consumer}")"
    [ -n "${binary}" ] || { echo "package: consumer binary not found" >&2; exit 1; }
    "${binary}" >/dev/null

    # A package must also say which components it carries: a request for a disabled
    # component fails at configure time, while an enabled component is accepted.
    local probe="${work}/${label}-probe"
    mkdir -p "${probe}"
    cat > "${probe}/CMakeLists.txt" <<'CMAKE'
cmake_minimum_required(VERSION 3.20)
project(component_probe LANGUAGES CXX)
find_package(tinyrpc 0.1 REQUIRED COMPONENTS tls)
CMAKE
    if [ "${tls}" = "ON" ]; then
        cmake -S "${probe}" -B "${probe}/build" -DCMAKE_PREFIX_PATH="${moved}" >/dev/null ||
            { echo "package: ${label} rejected its enabled tls component" >&2; exit 1; }
    else
        if cmake -S "${probe}" -B "${probe}/build" -DCMAKE_PREFIX_PATH="${moved}" >/dev/null 2>&1; then
            echo "package: a tls-disabled ${label} package claimed the tls component" >&2
            exit 1
        fi
    fi
    echo "package: ${label} installs, relocates, consumes via tinyrpc/tinyrpc.hpp and reports its components"
}

verify_install "compiled-default" "build/gcc/package-default" "OFF" "ON" "ON"
verify_install "compression-only" "build/gcc/package-compression" "OFF" "ON" "OFF"
verify_install "compiled-minimal" "build/gcc/package-minimal" "OFF" "OFF" "OFF"
verify_install "header-only" "build/gcc/package-header-only" "ON" "OFF" "OFF"

echo "package: find_package(tinyrpc), option combinations, umbrella consumers and CPack archive all pass"