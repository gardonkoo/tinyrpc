#!/usr/bin/env bash
# Build helper for tinyrpc.
#
# Usage:
#   scripts/build.sh [--toolchain gcc|clang] [mode]
#   scripts/build.sh                 # Release build with unit tests
#   scripts/build.sh asan            # AddressSanitizer build with unit tests
#   scripts/build.sh tsan            # ThreadSanitizer build with unit tests
#   scripts/build.sh ubsan           # UndefinedBehaviorSanitizer build with unit tests
#   scripts/build.sh san             # ASAN and UBSAN in one build with unit tests
#   scripts/build.sh bench           # Release build with benchmarks, and run them
#                                    # (TINYRPC_BENCH_RUN=0 builds only)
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
cpu_count="$(getconf _NPROCESSORS_ONLN 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 2)"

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
    san)
        # ASAN and UBSAN compose in one binary: they instrument different things and
        # neither owns the address space TSAN needs. The fuzz mode has always built
        # that way, so one tree can report a bounds violation and an arithmetic one
        # without a second configure.
        CONFIGURE_ARGS+=(-DTINYRPC_ENABLE_ASAN=ON -DTINYRPC_ENABLE_UBSAN=ON
                         -DTINYRPC_ENABLE_DEBUG=ON)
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

# ccache, when it is installed, goes in front of the compiler. Every mode recompiles the
# same eighty-odd translation units, and a change touches a handful of them, so a cache
# is what turns the second build of a tree into a link. Two modes are left out because
# their front end is not a compiler: iwyu puts its own launcher on each target, and fuzz
# goes through honggfuzz's wrapper, whose instrumentation is the point of that build and
# must never be answered from a cache. Nothing here is required — a machine without
# ccache configures exactly as it did before.
if [ "${MODE}" != "iwyu" ] && [ "${MODE}" != "fuzz" ] && command -v ccache >/dev/null 2>&1; then
    CONFIGURE_ARGS+=(-DCMAKE_CXX_COMPILER_LAUNCHER=ccache)
    echo "ccache: in front of ${TOOLCHAIN}"
fi

BUILD_DIR="${PROJECT_DIR}/build/${TOOLCHAIN}/${MODE}"
cmake "${CONFIGURE_ARGS[@]}" -B "${BUILD_DIR}"

# The include check reports one verdict per translation unit, and a build that
# stops at the first one turns every cleanup into a guessing game about what the
# next unit will say. Keep going there so a single run lists every unit at once;
# the exit status still reflects the failures.
if [ "${MODE}" = "iwyu" ]; then
    cmake --build "${BUILD_DIR}" -j "${cpu_count}" -- -k
else
    cmake --build "${BUILD_DIR}" -j "${cpu_count}"
fi

if [ "${MODE}" = "release" ] || [ "${MODE}" = "asan" ] || [ "${MODE}" = "san" ] \
    || [ "${MODE}" = "tsan" ] || [ "${MODE}" = "ubsan" ]; then
    # One binary per test file, so the suite parallelises cleanly: every server in
    # the tests binds port 0 and no two cases share state. That holds under a
    # sanitizer as well — a report names the case that made it, and ctest keeps a
    # failing test's output whole even when the run is concurrent — so every mode
    # takes all cores instead of leaving the slowest ones serial.
    ctest --test-dir "${BUILD_DIR}" --output-on-failure --parallel "${cpu_count}"
    bash "${PROJECT_DIR}/scripts/check_providers.sh" "${BUILD_DIR}/tests/tinyrpc_tests"
fi

# The bench mode runs its binaries by default so a developer gets numbers from one command.
# The gate sets TINYRPC_BENCH_RUN=0 and runs them itself, with JSON output and repetitions,
# because a second run would measure the same thing twice and cost the time of both.
if [ "${MODE}" = "bench" ] && [ "${TINYRPC_BENCH_RUN:-1}" != "0" ]; then
    "${BUILD_DIR}/bench/tinyrpc_bench" --benchmark_min_time=0.1s
    "${BUILD_DIR}/bench/tinyrpc_rpc_bench" --benchmark_min_time=0.1s
fi
