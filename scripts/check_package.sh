#!/usr/bin/env bash
# Install the project and consume the installed copy the way a user would.
#
# `install(EXPORT tinyrpcTargets)` alone produces a targets file nothing includes:
# `find_package(tinyrpc)` needs a `tinyrpcConfig.cmake` next to it, and that file
# has to re-find the packages the exported target depends on. Both failures are
# invisible to a build inside this tree, so the gate installs into a throwaway
# prefix, configures a separate project against it and runs the result.
set -eu

cd "$(dirname "${BASH_SOURCE[0]}")/.." || exit 2

prefix="$(mktemp -d)"
consumer="$(mktemp -d)"
trap 'rm -rf "${prefix}" "${consumer}"' EXIT

echo "package: installing into ${prefix}"
# Compression is off on purpose: this gate covers the header core on its own — the package
# a consumer gets from `find_package(tinyrpc)` with no components — and the component
# package has its own gate (check_components.sh) because it needs a whole OpenSSL build.
cmake -S . -B build/gcc/package \
    -DCMAKE_BUILD_TYPE=Release \
    -DTINYRPC_BUILD_TESTS=OFF \
    -DTINYRPC_BUILD_IDLC=OFF \
    -DTINYRPC_ENABLE_COMPRESSION=OFF \
    -DCMAKE_INSTALL_PREFIX="${prefix}" >/dev/null
cmake --build build/gcc/package --target install >/dev/null

# The notices are part of the installed package, not just of the repository. Check them
# before consuming the package so a missing install rule fails here by name.
for file in share/doc/tinyrpc/LICENSE share/doc/tinyrpc/THIRD_PARTY_NOTICES.md; do
    [ -s "${prefix}/${file}" ] || { echo "package: missing ${file}" >&2; exit 1; }
done
grep -q "MIT License" "${prefix}/share/doc/tinyrpc/LICENSE" ||
    { echo "package: installed LICENSE does not contain the MIT license" >&2; exit 1; }
grep -q "Apache License" "${prefix}/share/doc/tinyrpc/THIRD_PARTY_NOTICES.md" ||
    { echo "package: installed THIRD_PARTY_NOTICES.md has no complete license texts" >&2; exit 1; }

cat > "${consumer}/CMakeLists.txt" <<'CMAKE'
cmake_minimum_required(VERSION 3.20)
project(consumer LANGUAGES CXX)

# The version is part of the check: without a version file this call fails with
# "no suitable version found", which is the whole point of shipping one.
find_package(tinyrpc 0.1 REQUIRED)

add_executable(consumer main.cpp)
target_link_libraries(consumer PRIVATE tinyrpc::tinyrpc)
CMAKE

cat > "${consumer}/main.cpp" <<'CPP'
#include <tinyrpc/util/buffer.hpp>

int main() {
    tinyrpc::Buffer buffer;
    buffer.append(std::string_view("hello"));
    return buffer.size() == 5 ? 0 : 1;
}
CPP

echo "package: building a separate project against ${prefix}"
cmake -S "${consumer}" -B "${consumer}/build" -DCMAKE_PREFIX_PATH="${prefix}" >/dev/null
cmake --build "${consumer}/build" >/dev/null
"${consumer}/build/consumer"

echo "package: find_package(tinyrpc) works and the installed target links"

# A core-only install must also say so. The components are separate archives, and a
# request for one that this package does not carry has to fail at configure time with the
# component's name in it — a consumer that finds out at link time gets an unresolved
# symbol and no idea which package decided to leave the component out.
components="$(mktemp -d)"
trap 'rm -rf "${prefix}" "${consumer}" "${components}"' EXIT
cat > "${components}/CMakeLists.txt" <<'CMAKE'
cmake_minimum_required(VERSION 3.20)
project(component_probe LANGUAGES CXX)
find_package(tinyrpc 0.1 REQUIRED COMPONENTS tls)
CMAKE

if cmake -S "${components}" -B "${components}/build" -DCMAKE_PREFIX_PATH="${prefix}" >/dev/null 2>&1; then
    echo "package: a core-only package claimed the tls component" >&2
    exit 1
fi

echo "package: find_package(tinyrpc COMPONENTS tls) fails on a core-only package, as it should"
