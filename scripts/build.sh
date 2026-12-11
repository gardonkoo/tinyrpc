#!/usr/bin/env bash
# Build helper for tinyrpc.
#
# Usage:
#   scripts/build.sh                 # Release build with unit tests
#   scripts/build.sh asan            # AddressSanitizer build with unit tests
#   scripts/build.sh tsan            # ThreadSanitizer build with unit tests
#   scripts/build.sh bench           # Release build with benchmarks
#   scripts/build.sh fuzz            # clang build with fuzz targets
#   scripts/build.sh iwyu            # Release build that fails on an unused include
set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${PROJECT_DIR}/build/release"

MODE="${1:-release}"

CONFIGURE_ARGS=(-S "${PROJECT_DIR}" -DCMAKE_BUILD_TYPE=Release -DTINYRPC_BUILD_TESTS=ON)

case "${MODE}" in
    release)
        BUILD_DIR="${PROJECT_DIR}/build/release"
        ;;
    asan)
        BUILD_DIR="${PROJECT_DIR}/build/asan"
        CONFIGURE_ARGS+=(-DTINYRPC_ENABLE_ASAN=ON -DTINYRPC_ENABLE_DEBUG=ON)
        ;;
    tsan)
        BUILD_DIR="${PROJECT_DIR}/build/tsan"
        CONFIGURE_ARGS+=(-DTINYRPC_ENABLE_TSAN=ON -DTINYRPC_ENABLE_DEBUG=ON)
        ;;
    bench)
        BUILD_DIR="${PROJECT_DIR}/build/bench"
        CONFIGURE_ARGS=(-S "${PROJECT_DIR}" -DCMAKE_BUILD_TYPE=Release -DTINYRPC_BUILD_BENCHMARK=ON)
        ;;
    fuzz)
        BUILD_DIR="${PROJECT_DIR}/build/fuzz"
        CONFIGURE_ARGS=(-S "${PROJECT_DIR}" -DCMAKE_BUILD_TYPE=RelWithDebInfo
                        -DCMAKE_CXX_COMPILER=clang++
                        -DTINYRPC_BUILD_FUZZ=ON)
        ;;
    iwyu)
        BUILD_DIR="${PROJECT_DIR}/build/iwyu"
        CONFIGURE_ARGS+=(-DTINYRPC_ENABLE_IWYU=ON)
        ;;
    *)
        echo "unknown mode: ${MODE}" >&2
        exit 1
        ;;
esac

cmake "${CONFIGURE_ARGS[@]}" -B "${BUILD_DIR}"
cmake --build "${BUILD_DIR}" -j "$(nproc)"

if [ "${MODE}" = "release" ] || [ "${MODE}" = "asan" ] || [ "${MODE}" = "tsan" ]; then
    # One binary per test file, so the suite parallelises cleanly: every server in
    # the tests binds port 0. The Release run is the long one and takes all cores;
    # the sanitizer runs stay serial, because their failures are the ones read by
    # hand and a concurrent run only blurs which case produced the report.
    if [ "${MODE}" = "release" ]; then
        ctest --test-dir "${BUILD_DIR}" --output-on-failure --parallel "$(nproc)"
    else
        ctest --test-dir "${BUILD_DIR}" --output-on-failure
    fi
fi

if [ "${MODE}" = "bench" ]; then
    "${BUILD_DIR}/bench/tinyrpc_bench" --benchmark_min_time=0.1s
    "${BUILD_DIR}/bench/tinyrpc_rpc_bench" --benchmark_min_time=0.1s
fi
