#!/usr/bin/env bash
# Install the project and consume the installed copy the way a user would.
#
# `install(EXPORT tinyrpcTargets)` alone produces a targets file nothing includes:
# `find_package(tinyrpc)` needs a `tinyrpcConfig.cmake` next to it, and that file
# has to re-find the packages the exported target depends on. Both failures are
# invisible to a build inside this tree, so the gate installs into a throwaway
# prefix, moves the prefix to prove relocatability, configures a separate project
# against the moved copy and runs the result. It covers both delivery modes
# (compiled core and header-only), the public umbrella header, the notice files
# and the CPack archive channel.
set -eu

cd "$(dirname "${BASH_SOURCE[0]}")/.." || exit 2

root="$(pwd)"
version="$(sed -n 's/^#define TINYRPC_VERSION_MAJOR \([0-9][0-9]*\)$/\1/p' include/tinyrpc/version.hpp).$(sed -n 's/^#define TINYRPC_VERSION_MINOR \([0-9][0-9]*\)$/\1/p' include/tinyrpc/version.hpp).$(sed -n 's/^#define TINYRPC_VERSION_PATCH \([0-9][0-9]*\)$/\1/p' include/tinyrpc/version.hpp)"

work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

make_consumer() {
    local dir="$1"
    mkdir -p "${dir}"
    cat > "${dir}/CMakeLists.txt" <<'CMAKE'
cmake_minimum_required(VERSION 3.20)
project(consumer LANGUAGES CXX)

# The version is part of the check: without a version file this call fails with
# "no suitable version found", which is the whole point of shipping one.
find_package(tinyrpc 0.1 REQUIRED)

add_executable(consumer main.cpp)
target_link_libraries(consumer PRIVATE tinyrpc::tinyrpc)
CMAKE

    cat > "${dir}/main.cpp" <<'CPP'
#include <tinyrpc/tinyrpc.hpp>

#include <cstdio>
#include <string_view>

int main() {
    tinyrpc::Buffer buffer;
    buffer.append(std::string_view("hello"));
    if (buffer.size() != 5U) {
        return 1;
    }
    std::printf("tinyrpc %s\n", std::string(TINYRPC_VERSION_STRING).c_str());
    return 0;
}
CPP
}

verify_install() {
    local label="$1"
    local build="$2"
    local include_umbrella="$3"
    local prefix="${work}/${label}-prefix"
    local moved="${work}/${label}-prefix-moved"
    local consumer="${work}/${label}-consumer"
    local build_consumer="${work}/${label}-consumer-build"

    echo "package: installing ${label} into ${prefix}"
    cmake -S . -B "${build}" \
        -DCMAKE_BUILD_TYPE=Release \
        -DTINYRPC_BUILD_TESTS=OFF \
        -DTINYRPC_BUILD_IDLC=OFF \
        -DTINYRPC_ENABLE_COMPRESSION=OFF \
        -DTINYRPC_ENABLE_TLS=OFF \
        -DTINYRPC_HEADER_ONLY="${include_umbrella}" \
        -DCMAKE_INSTALL_PREFIX="${prefix}" >/dev/null
    cmake --build "${build}" --target install >/dev/null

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
    make_consumer "${consumer}"
    echo "package: building a separate ${label} consumer against moved prefix ${moved}"
    cmake -S "${consumer}" -B "${build_consumer}" \
        -DCMAKE_PREFIX_PATH="${moved}" \
        -DCMAKE_BUILD_TYPE=Release >/dev/null
    cmake --build "${build_consumer}" >/dev/null
    "${build_consumer}/consumer" >/dev/null

    # A core-only install must also say so. The components are separate archives, and a
    # request for one that this package does not carry has to fail at configure time.
    local probe="${work}/${label}-probe"
    mkdir -p "${probe}"
    cat > "${probe}/CMakeLists.txt" <<'CMAKE'
cmake_minimum_required(VERSION 3.20)
project(component_probe LANGUAGES CXX)
find_package(tinyrpc 0.1 REQUIRED COMPONENTS tls)
CMAKE
    if cmake -S "${probe}" -B "${probe}/build" -DCMAKE_PREFIX_PATH="${moved}" >/dev/null 2>&1; then
        echo "package: a core-only ${label} package claimed the tls component" >&2
        exit 1
    fi
    echo "package: ${label} installs, relocates, consumes via tinyrpc/tinyrpc.hpp and rejects tls"
}

verify_install "compiled-core" "build/gcc/package" "OFF"
verify_install "header-only" "build/gcc/package-header-only" "ON"

echo "package: find_package(tinyrpc), umbrella consumers and CPack archive all pass"