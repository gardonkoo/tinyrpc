#!/usr/bin/env bash
# Build helper for tinyrpc.
#
# Usage:
#   scripts/build.sh [--toolchain gcc|clang] [mode]
#   scripts/build.sh                 # Release build with unit tests
#   scripts/build.sh asan            # AddressSanitizer build with unit tests
#   scripts/build.sh tsan            # ThreadSanitizer build with unit tests
#   scripts/build.sh ubsan           # UndefinedBehaviorSanitizer build with unit tests
#   scripts/build.sh bench           # Release build with benchmarks
#   scripts/build.sh fuzz            # ASan+UBSan build with the honggfuzz targets
#   scripts/build.sh iwyu            # Release build that fails on an unused include
#
# The toolchain flag chooses the compiler for this configure. The library is
# header-only, so both have to accept every header, and one tree never mixes
# them. Build trees live under build/<toolchain>/<mode>, so a GCC tree and a
# Clang tree sit next to each other and neither rebuilds the other's objects.
#
# Without the flag the toolchain follows CXX: a clang++ there means clang, and
# anything else means gcc, which is what an unconfigured Linux box does.
#
# The fuzz mode takes its compiler from FUZZ_CXX when that is set, which is how
# scripts/fuzz.sh hands it honggfuzz's own wrapper (hfuzz-g++ / hfuzz-clang++) and
# gets the coverage feedback with it. A wrapper is an exec front end, so the tree
# the configure lands in is still named after the compiler underneath.
set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

MODE="release"
TOOLCHAIN=""
TOOLCHAIN_GIVEN=0
while [ $# -gt 0 ]; do
    case "$1" in
        --toolchain)
            TOOLCHAIN="${2:?--toolchain needs gcc or clang}"
            TOOLCHAIN_GIVEN=1
            shift 2
            ;;
        -*)
            echo "unknown option: $1" >&2
            exit 2
            ;;
        *)
            MODE="$1"
            shift
            ;;
    esac
done

# The fuzz targets are plain executables driven by honggfuzz, so they build with
# either compiler. FUZZ_CXX only changes which compiler front end is used, never
# which toolchain names the tree.
if [ -z "${TOOLCHAIN}" ]; then
    case "$(basename "${CXX:-g++}")" in
        *clang*) TOOLCHAIN=clang ;;
        *) TOOLCHAIN=gcc ;;
    esac
fi
case "${TOOLCHAIN}" in
    gcc|clang) ;;
    *)
        echo "unknown toolchain: ${TOOLCHAIN} (use gcc or clang)" >&2
        exit 2
        ;;
esac

CONFIGURE_ARGS=(-S "${PROJECT_DIR}" -DCMAKE_BUILD_TYPE=Release -DTINYRPC_BUILD_TESTS=ON
                -DTINYRPC_CXX_COMPILER="${TOOLCHAIN}")

case "${MODE}" in
    release)
        ;;
    asan)
        CONFIGURE_ARGS+=(-DTINYRPC_ENABLE_ASAN=ON -DTINYRPC_ENABLE_DEBUG=ON)
        ;;
    tsan)
        CONFIGURE_ARGS+=(-DTINYRPC_ENABLE_TSAN=ON -DTINYRPC_ENABLE_DEBUG=ON)
        ;;
    ubsan)
        CONFIGURE_ARGS+=(-DTINYRPC_ENABLE_UBSAN=ON -DTINYRPC_ENABLE_DEBUG=ON)
        ;;
    bench)
        CONFIGURE_ARGS=(-S "${PROJECT_DIR}" -DCMAKE_BUILD_TYPE=Release
                        -DTINYRPC_BUILD_BENCHMARK=ON
                        -DTINYRPC_CXX_COMPILER="${TOOLCHAIN}")
        ;;
    fuzz)
        # A fuzz build that only reports crashes is worth less than one that reports
        # the memory and arithmetic errors behind them, so this mode always carries
        # both sanitizers: they compose, and a report is a failure because UBSan is
        # told not to recover.
        CONFIGURE_ARGS=(-S "${PROJECT_DIR}" -DCMAKE_BUILD_TYPE=RelWithDebInfo
                        -DTINYRPC_BUILD_FUZZ=ON
                        -DTINYRPC_ENABLE_ASAN=ON
                        -DTINYRPC_ENABLE_UBSAN=ON
                        -DTINYRPC_CXX_COMPILER="${FUZZ_CXX:-${TOOLCHAIN}}")
        ;;
    iwyu)
        CONFIGURE_ARGS+=(-DTINYRPC_ENABLE_IWYU=ON)
        ;;
    *)
        echo "unknown mode: ${MODE}" >&2
        exit 1
        ;;
esac

BUILD_DIR="${PROJECT_DIR}/build/${TOOLCHAIN}/${MODE}"
cmake "${CONFIGURE_ARGS[@]}" -B "${BUILD_DIR}"

# The include check reports one verdict per translation unit, and a build that
# stops at the first one turns every cleanup into a guessing game about what the
# next unit will say. Keep going there so a single run lists every unit at once;
# the exit status still reflects the failures.
if [ "${MODE}" = "iwyu" ]; then
    cmake --build "${BUILD_DIR}" -j "$(nproc)" -- -k
else
    cmake --build "${BUILD_DIR}" -j "$(nproc)"
fi

if [ "${MODE}" = "release" ] || [ "${MODE}" = "asan" ] || [ "${MODE}" = "tsan" ] \
    || [ "${MODE}" = "ubsan" ]; then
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
