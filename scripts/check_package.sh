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
cmake -S . -B build/gcc/package \
    -DCMAKE_BUILD_TYPE=Release \
    -DTINYRPC_BUILD_TESTS=OFF \
    -DTINYRPC_BUILD_IDLC=OFF \
    -DCMAKE_INSTALL_PREFIX="${prefix}" >/dev/null
cmake --build build/gcc/package --target install >/dev/null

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
