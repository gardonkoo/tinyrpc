#!/usr/bin/env bash
# Run the fuzz entry points under Honggfuzz.
#
#   scripts/fuzz.sh [--toolchain gcc|clang] [--seconds N] [target...]
#   scripts/fuzz.sh --list-targets
#
# --list-targets prints the entry points declared in fuzz/CMakeLists.txt, one per
# line, and does nothing else: no compiler, no engine, no build. That is what lets
# the CI matrix be read from the file that defines the targets instead of a second
# copy that drifts the first time someone adds one.
#
# The engine is honggfuzz, not libFuzzer: libFuzzer lives inside the Clang runtime,
# and that made fuzzing the one gate that could not run under both compilers. Each
# target is an ordinary executable whose entry point is tinyrpc_fuzz_one_input, and
# a file-driven main runs it: honggfuzz feeds the same binary through its ___FILE___
# placeholder, and the same binary replays a saved crash with nothing installed.
#
# The verdict is taken from the workspace, not from the exit status: a target that
# dies leaves the input that killed it behind, named after the signal, and that is
# the file this script fails on. honggfuzz itself is happy to keep going.
#
# Requirements: honggfuzz with its hfuzz_cc wrappers on PATH (see README), and the
# toolchain the targets are built with.

set -euo pipefail

# A non-login shell does not see the wrapper honggfuzz installs into /usr/local/bin.
export PATH="/usr/local/bin:${HOME}/.local/bin:${PATH}"

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

TOOLCHAIN="gcc"
SECONDS_PER_TARGET="${FUZZ_SECONDS:-60}"
LIST_ONLY=0
TARGETS=()
while [ $# -gt 0 ]; do
    case "$1" in
        --toolchain)
            TOOLCHAIN="${2:?--toolchain needs gcc or clang}"
            shift 2
            ;;
        --seconds)
            SECONDS_PER_TARGET="${2:?--seconds needs a number}"
            shift 2
            ;;
        --list-targets)
            LIST_ONLY=1
            shift
            ;;
        -*)
            echo "unknown option: $1" >&2
            exit 2
            ;;
        *)
            TARGETS+=("$1")
            shift
            ;;
    esac
done

if [ "${LIST_ONLY}" = 1 ]; then
    sed -n 's/.*IN ITEMS *\([^)]*\)).*/\1/p' "${PROJECT_DIR}/fuzz/CMakeLists.txt" |
        tr -s ' ' '\n' |
        sed '/^$/d; s/^/fuzz_/'
    exit 0
fi

case "${TOOLCHAIN}" in
    gcc) WRAPPER=hfuzz-g++ ;;
    clang) WRAPPER=hfuzz-clang++ ;;
    *)
        echo "unknown toolchain: ${TOOLCHAIN} (use gcc or clang)" >&2
        exit 2
        ;;
esac

for tool in honggfuzz "${WRAPPER}"; do
    if ! command -v "${tool}" >/dev/null 2>&1; then
        echo "${tool} is not on PATH. Build and install honggfuzz first (README, Fuzzing)." >&2
        exit 2
    fi
done

# The wrapper is what adds the coverage feedback; build.sh reads it from FUZZ_CXX,
# so the tree stays named after the compiler underneath the wrapper.
FUZZ_CXX="$(command -v "${WRAPPER}")" \
    bash "${PROJECT_DIR}/scripts/build.sh" --toolchain "${TOOLCHAIN}" fuzz

BUILD_DIR="${PROJECT_DIR}/build/${TOOLCHAIN}/fuzz"
# add_subdirectory(fuzz) puts its targets one level below the tree root, the way
# the tests land in build/<toolchain>/<mode>/tests.
TARGET_DIR="${BUILD_DIR}/fuzz"

if [ "${#TARGETS[@]}" -eq 0 ]; then
    mapfile -t TARGETS < <(find "${TARGET_DIR}" -maxdepth 1 -type f -perm -u+x \
                                -name 'fuzz_*' -printf '%f\n' | sort)
fi

if [ "${#TARGETS[@]}" -eq 0 ]; then
    echo "no fuzz targets found in ${TARGET_DIR}" >&2
    exit 1
fi

# A seed has to be non-empty to be worth mutating, and three shapes cover what the
# entry points parse: packed fields, a protocol line, and text.
write_seeds() {
    local dir="$1"
    mkdir -p "${dir}"
    printf '\x00\x01\x02\x03\x7f' > "${dir}/packed"
    printf 'GET /status HTTP/1.0\r\nHost: localhost\r\n\r\n' > "${dir}/request"
    printf 'service Echo {\n  void call();\n}\n' > "${dir}/text"
}

# A generated corpus, when a target has one, replaces guessing at what its input looks like
# from what the generic seeds happen to be. fuzz/corpus/generate_<name>_seeds.py writes the
# shapes the parser must accept and the ones it must refuse into the same input directory,
# because a rejection branch is as worth mutating around as an acceptance one. The same
# script runs in the test build, so a seed that drifts from the format fails a test rather
# than here.
add_corpus() {
    local target="$1" seeds="$2"
    local generator="${PROJECT_DIR}/fuzz/corpus/generate_${target#fuzz_}_seeds.py"
    if [ -f "${generator}" ]; then
        python3 "${generator}" --output "${seeds}"
    fi
}

FAILURES=0
for target in "${TARGETS[@]}"; do
    binary="${TARGET_DIR}/${target}"
    if [ ! -x "${binary}" ]; then
        echo "missing target ${target} in ${TARGET_DIR}" >&2
        FAILURES=$((FAILURES + 1))
        continue
    fi

    work="${BUILD_DIR}/honggfuzz/${target}"
    seeds="${work}/input"
    out="${work}/out"
    rm -rf "${work}"
    write_seeds "${seeds}"
    add_corpus "${target}" "${seeds}"
    mkdir -p "${out}"

    # Replay one seed first: a target that cannot survive its own seed is a broken
    # build, and saying so here beats reading it out of a fuzzing log.
    if ! "${binary}" "${seeds}/packed" > "${work}/replay.log" 2>&1; then
        echo "FAILED: ${target} crashed on its own seed:" >&2
        sed -n '1,40p' "${work}/replay.log" >&2
        FAILURES=$((FAILURES + 1))
        continue
    fi

    echo "fuzzing ${target} for ${SECONDS_PER_TARGET}s"
    status=0
    # SIGINT is how honggfuzz is meant to be stopped: it prints its counters and
    # leaves the crash files behind, instead of being killed mid-write.
    ( cd "${out}" && timeout --signal=INT --kill-after=15s "${SECONDS_PER_TARGET}" \
        honggfuzz -i "${seeds}" -W "${out}" -n "${HFUZZ_THREADS:-4}" \
        -- "${binary}" ___FILE___ ) > "${work}/honggfuzz.log" 2>&1 || status=$?

    case "${status}" in
        0 | 124 | 130) ;;
        *)
            echo "FAILED: honggfuzz exited with ${status} on ${target}" >&2
            tail -40 "${work}/honggfuzz.log" >&2
            FAILURES=$((FAILURES + 1))
            ;;
    esac

    # honggfuzz names a saved crash after the signal that ended the target, so the
    # same test catches a SIGSEGV and the SIGABRT/SIGILL a sanitizer raises.
    mapfile -t crashes < <(find "${out}" -maxdepth 1 -type f -name 'SIG*' | sort)
    if [ "${#crashes[@]}" -gt 0 ]; then
        echo "FAILED: ${target} left ${#crashes[@]} crashing input(s); first: ${crashes[0]}" >&2
        tail -40 "${work}/honggfuzz.log" >&2
        FAILURES=$((FAILURES + 1))
    fi
done

if [ "${FAILURES}" -ne 0 ]; then
    echo "${FAILURES} fuzz target(s) failed" >&2
    exit 1
fi

echo "fuzzed ${#TARGETS[@]} target(s) for ${SECONDS_PER_TARGET}s each: no crash"
