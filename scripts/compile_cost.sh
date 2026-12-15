#!/usr/bin/env bash
# Measure what including one public header costs, so a claim about compile time can be
# checked instead of believed.
#
# A number from one run says more about the machine than about the tree: the same header
# measured twice on a busy box can differ by half. Every header is therefore compiled
# several times and the smallest time is reported, which is the run that found an idle
# machine and is the closest thing to a measurement this cheap.
#
# What the probe measures is parsing, not codegen: `-fsyntax-only` stops before the object
# is written, which is the part pimpl and out-of-line bodies are supposed to shrink. The
# trivial translation unit is measured first and used as the baseline, because a compiler
# that takes 400 ms to include <string> is a fact about the machine, not about this library.
#
# Usage:
#   scripts/compile_cost.sh                    # default header set, 3 runs each
#   scripts/compile_cost.sh --reps 5           # more runs, tighter minimum
#   scripts/compile_cost.sh --compiler clang++ # a different compiler
#   scripts/compile_cost.sh --only rpc/rpc_server.hpp
#
# Environment:
#   CXX        compiler to use (default: g++)
#   INCLUDE    include directory (default: include)
#
# Exit status is 0 even when a header is expensive: this script reports, it does not gate.
# A gate on a wall clock number is a gate that fails for reasons that have nothing to do
# with the change.
set -u

cd "$(dirname "${BASH_SOURCE[0]}")/.." || exit 2

CXX="${CXX:-g++}"
INCLUDE="${INCLUDE:-include}"
REPS=3

headers=(
    rpc/rpc_server.hpp
    rpc/rpc_channel.hpp
    net/connection.hpp
    http2/server.hpp
    idl/parser.hpp
    config/json.hpp
    config/ini.hpp
)

while [ $# -gt 0 ]; do
    case "$1" in
        --reps)
            REPS="${2:-}"
            shift 2
            ;;
        --compiler)
            CXX="${2:-g++}"
            shift 2
            ;;
        --only)
            headers=("${2:-}")
            shift 2
            ;;
        --help | -h)
            sed -n '2,30p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

case "${REPS}" in
    '' | *[!0-9]*) echo "compile_cost: --reps must be a positive integer" >&2; exit 2 ;;
esac
[ "${REPS}" -gt 0 ] || { echo "compile_cost: --reps must be at least 1" >&2; exit 2; }

if ! command -v "${CXX}" >/dev/null 2>&1; then
    echo "compile_cost: ${CXX} not found (set CXX)" >&2
    exit 2
fi

work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

# Milliseconds for the fastest of REPS runs of one translation unit.
measure() {
    local unit="$1" best="" start end elapsed i
    for i in $(seq 1 "${REPS}"); do
        start="$(date +%s%N)"
        "${CXX}" -std=c++17 -I "${INCLUDE}" -fsyntax-only "${unit}" -o /dev/null 2>/dev/null
        end="$(date +%s%N)"
        elapsed=$(((end - start) / 1000000))
        if [ -z "${best}" ] || [ "${elapsed}" -lt "${best}" ]; then
            best="${elapsed}"
        fi
    done
    printf '%s' "${best}"
}

printf '%s\n' 'int main() { return 0; }' >"${work}/empty.cpp"
baseline="$(measure "${work}/empty.cpp")"

echo "compile_cost: ${CXX} $( "${CXX}" --version | head -n 1 | sed 's/.* \([0-9][0-9.]*\).*/\1/' )" \
    "on $(uname -m), ${REPS} run(s) each, fastest reported"
echo "compile_cost: trivial translation unit is ${baseline} ms"
echo
printf '%-28s %8s %10s %8s\n' header total_ms above_ms lines
printf '%-28s %8s %10s %8s\n' ------ -------- -------- -----

for header in "${headers[@]}"; do
    path="${INCLUDE}/tinyrpc/${header}"
    if [ ! -f "${path}" ]; then
        printf '%-28s %8s %10s %8s\n' "${header}" "-" "-" "missing"
        continue
    fi
    printf '#include "tinyrpc/%s"\nint main() { return 0; }\n' "${header}" >"${work}/probe.cpp"
    if ! "${CXX}" -std=c++17 -I "${INCLUDE}" -fsyntax-only "${work}/probe.cpp" -o /dev/null 2>/dev/null; then
        printf '%-28s %8s %10s %8s\n' "${header}" "-" "-" "does not parse"
        continue
    fi
    total="$(measure "${work}/probe.cpp")"
    printf '%-28s %8s %10s %8s\n' "${header}" "${total}" "$((total - baseline))" \
        "$(wc -l <"${path}")"
done

echo
echo "compile_cost: above_ms is what this header adds over an empty unit; that is the part"
echo "compile_cost: moving a body out of a header is supposed to remove from a consumer."