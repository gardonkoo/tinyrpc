#!/usr/bin/env bash
# Run clang-tidy over the translation units this project builds.
#
# The configuration lives in .clang-tidy at the repository root; this script only
# makes sure a compile database exists and then drives the tool over the TUs of
# this project (never over the fetched dependencies, which are third-party code
# with their own style).
#
# The tree is configured, not compiled: configure writes the compile database and the
# IDL generation target produces the fixtures, which is everything the analyser reads.
# See the note above the configure call.
#
# Usage:
#   scripts/tidy.sh                     every translation unit; this is the gate
#   scripts/tidy.sh --changed           what the working tree touches, for the
#                                       edit-compile loop and for the pull
#                                       request pass (base defaults to HEAD)
#   scripts/tidy.sh --changed --base X  the same, measured against commit X
#   scripts/tidy.sh --shard 1/2         a slice of whatever the other flags left,
#                                       so two jobs can split the pass between them
#
# --changed keeps a translation unit when its own source changed, when it includes
# a changed header, or when it reaches one through another header: the tree is
# walked as the include graph it is, so moving an implementation into a new nested
# header does not hide its includers from the check. A change to the build
# definition, to the check set, to this script or to an IDL document re-aims every
# translation unit at once and falls back to the full run, so the narrowed pass can
# narrow the work but not the coverage it stands for. Every push to main takes the
# full pass, which is the backstop for a header whose dependents the graph does not
# name.
#
# --shard partitions by a checksum of the path, which is stable across runs and
# independent of the order the compile database happens to list the units in:
# shard i of n takes the units where cksum(path) % n == i-1. Every unit lands in
# exactly one shard, so n jobs together cover what one job covered.
#
# Environment:
#   TIDY        the clang-tidy binary (default: clang-tidy from PATH)
#   BUILD_DIR   where the compile database is generated (default: build/gcc/tidy)
#   JOBS        parallel TUs (default: nproc, capped at 4)
set -u

cd "$(dirname "${BASH_SOURCE[0]}")/.." || exit 2

TIDY="${TIDY:-clang-tidy}"
BUILD_DIR="${BUILD_DIR:-build/gcc/tidy}"
# One clang-tidy process holds roughly a gigabyte while it parses every header in
# the include graph, so a small machine that can run 8 compilers at once cannot
# keep 8 analysers resident: past four the extra ones swap and the wall clock goes
# up. The cap is a memory ceiling, not a correctness one.
default_jobs=$(nproc 2>/dev/null || echo 4)
[ "${default_jobs}" -gt 4 ] && default_jobs=4
JOBS="${JOBS:-${default_jobs}}"

only_changed=0
base=HEAD
shard_index=0
shard_total=0
while [ $# -gt 0 ]; do
    case $1 in
        --changed) only_changed=1 ;;
        --base)
            base=${2:?--base needs a git ref}
            shift
            ;;
        --shard)
            spec="${2:-}"
            if [ -z "${spec}" ]; then
                echo "tidy: --shard needs INDEX/TOTAL" >&2
                exit 2
            fi
            case "${spec}" in
                */*/*)
                    echo "tidy: --shard takes one INDEX/TOTAL, got ${spec}" >&2
                    exit 2
                    ;;
                */*) ;;
                *)
                    echo "tidy: --shard needs INDEX/TOTAL, got ${spec}" >&2
                    exit 2
                    ;;
            esac
            shard_index=${spec%%/*}
            shard_total=${spec##*/}
            # Both halves are checked on their own: "1/" and "/2" concatenate into a
            # string that looks numeric, and an empty half would reach the arithmetic
            # tests below as a syntax error rather than a message.
            case "${shard_index}" in
                '' | *[!0-9]*)
                    echo "tidy: --shard needs a numeric index, got ${spec}" >&2
                    exit 2
                    ;;
            esac
            case "${shard_total}" in
                '' | *[!0-9]*)
                    echo "tidy: --shard needs a numeric total, got ${spec}" >&2
                    exit 2
                    ;;
            esac
            if [ "${shard_total}" -lt 1 ] || [ "${shard_index}" -lt 1 ] ||
                [ "${shard_index}" -gt "${shard_total}" ]; then
                echo "tidy: --shard ${spec} is outside 1..TOTAL" >&2
                exit 2
            fi
            shift
            ;;
        *)
            echo "tidy: unknown argument: $1" >&2
            exit 2
            ;;
    esac
    shift
done

if ! command -v "${TIDY}" >/dev/null 2>&1; then
    echo "tidy: ${TIDY} not found (set TIDY)" >&2
    exit 2
fi

# The verdict is the gate only when it comes from the line the gate was measured
# against. A newer clang-tidy adds checks the tree has never been judged by, and
# .clang-tidy turns every one of them into an error, so a newer binary reports
# hundreds of findings in code the change never touched: the run looks red while
# saying nothing about the pull request. Ubuntu 24.04 packages that line as
# clang-tidy-18, which is the binary ci.yml drives, so another line is refused
# here rather than used to judge by another rule book.
expected_series=18
reported_version="$("${TIDY}" --version 2>/dev/null |
    sed -n 's/^.*LLVM version \([0-9][0-9.]*\).*$/\1/p' | head -1)"
case "${reported_version}" in
    "${expected_series}".*) ;;
    *)
        echo "tidy: ${TIDY} is not the ${expected_series} line this gate is measured against" >&2
        echo "tidy: it reports: ${reported_version:-<no LLVM version>}" >&2
        echo "tidy: apt install clang-tidy-${expected_series} and then run" >&2
        echo "tidy: TIDY=clang-tidy-${expected_series} scripts/tidy.sh" >&2
        exit 2
        ;;
esac

# The tests are part of the subject: they include the public headers, which is how
# a header-only library gets analysed at all. What the run needs from the build is
# narrower than a build: the compile database, which configure writes, and the IDL
# fixtures, which are generated headers — analysing a tree that never generated them
# turns one missing include into a screen of cascade diagnostics.
#
# So only the generation target is built. Compiling the tree was the largest single
# line item in this job, about two minutes of a five-minute shard, and the analyser
# never reads an object file. The full build stays as the fallback for a tree that
# does not declare the target.
cmake -S . -B "${BUILD_DIR}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DTINYRPC_BUILD_TESTS=ON \
    -DTINYRPC_CXX_COMPILER=gcc \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON >/dev/null || exit 1
if ! cmake --build "${BUILD_DIR}" --target tinyrpc_idl_generated \
    -j "$(nproc 2>/dev/null || echo 4)" >/dev/null 2>&1; then
    echo "tidy: no generation target, falling back to the full build" >&2
    cmake --build "${BUILD_DIR}" -j "$(nproc 2>/dev/null || echo 4)" >/dev/null || exit 1
fi

database="${BUILD_DIR}/compile_commands.json"
if [ ! -f "${database}" ]; then
    echo "tidy: ${database} was not generated" >&2
    exit 1
fi

mapfile -t units < <(
    grep -o '"file": *"[^"]*"' "${database}" |
        sed 's/.*"\(.*\)"$/\1/' |
        grep -v '/_deps/' |
        sort -u
)
if [ "${#units[@]}" -eq 0 ]; then
    echo "tidy: no translation units in ${database}" >&2
    exit 1
fi

# tidy-select: begin
# The walk lives in scripts/changed_tus.py because include-what-you-use narrows its
# pass the same way, and a narrowed pass that misses a unit reports a vacuous pass
# while looking green. The exit status is the instruction: 10 re-aims every unit,
# 11 leaves nothing to check, and anything else this driver cannot answer ends in
# the full pass, which is slower and therefore safe.
if [ "${only_changed}" = 1 ]; then
    selection=$(mktemp)
    python3 scripts/changed_tus.py --base "${base}" --database "${database}" --root . \
        >"${selection}"
    status=$?
    mapfile -t units <"${selection}"
    rm -f "${selection}"
    case "${status}" in
        0)
            if [ "${#units[@]}" -eq 0 ]; then
                echo "tidy: nothing to check"
                exit 0
            fi
            ;;
        11)
            echo "tidy: nothing to check, no translation unit reaches what changed"
            exit 0
            ;;
        *)
            echo "tidy: running the full check" >&2
            mapfile -t units < <(
                grep -o '"file": *"[^"]*"' "${database}" |
                    sed 's/.*"\(.*\)"$/\1/' |
                    grep -v '/_deps/' |
                    sort -u
            )
            ;;
    esac
fi
# tidy-select: end

# tidy-shard: begin
if [ "${shard_total}" -gt 1 ]; then
    kept=()
    for unit in "${units[@]}"; do
        slot=$(printf '%s' "${unit}" | cksum | cut -d' ' -f1)
        if [ $((slot % shard_total)) -eq $((shard_index - 1)) ]; then
            kept+=("${unit}")
        fi
    done
    echo "tidy: shard ${shard_index}/${shard_total}, ${#kept[@]} of ${#units[@]} translation units"
    units=("${kept[@]}")
    if [ "${#units[@]}" -eq 0 ]; then
        echo "tidy: shard ${shard_index}/${shard_total} has nothing to check"
        exit 0
    fi
fi
# tidy-shard: end

echo "tidy: ${#units[@]} translation units, ${JOBS} in parallel, $(date -u +%H:%M:%S)"

work=$(mktemp -d)
trap 'rm -rf "${work}"' EXIT

# One clang-tidy process per translation unit: the tool is single threaded, so
# parallelism comes from running several of them. Each writes its own log, keyed
# by a checksum of the unit path, and appends to a shared list when it reports
# something the caller has to see.
cat >"${work}/run.sh" <<'RUN'
#!/usr/bin/env bash
unit=$1
slot=$(printf '%s' "${unit}" | cksum | cut -d' ' -f1)
out="${TIDY_OUT}/${slot}.log"
if output=$("${TIDY}" -p "${TIDY_DB}" "${unit}" 2>&1) &&
    ! printf '%s' "${output}" | grep -q 'warning:'; then
    printf '%s\n' "${output}" >"${out}"
else
    printf '%s\n' "${output}" >"${out}"
    printf '%s\n' "${unit}" >>"${TIDY_OUT}/failed.list"
fi
RUN
chmod +x "${work}/run.sh"

export TIDY BUILD_DIR TIDY_DB="${BUILD_DIR}" TIDY_OUT="${work}"
printf '%s\0' "${units[@]}" | xargs -0 -P "${JOBS}" -n 1 "${work}/run.sh"

failed=0
if [ -s "${work}/failed.list" ]; then
    while IFS= read -r unit; do
        slot=$(printf '%s' "${unit}" | cksum | cut -d' ' -f1)
        printf '%s\n' "--- ${unit}" >&2
        cat "${work}/${slot}.log" >&2
        failed=$((failed + 1))
    done <"${work}/failed.list"
fi

if [ "${failed}" -ne 0 ]; then
    echo "tidy: ${failed} of ${#units[@]} translation units reported diagnostics" >&2
    exit 1
fi
echo "tidy: ${#units[@]} translation units clean in ${SECONDS}s"
