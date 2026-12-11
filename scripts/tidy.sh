#!/usr/bin/env bash
# Run clang-tidy over the translation units this project builds.
#
# The configuration lives in .clang-tidy at the repository root; this script only
# makes sure a compile database exists and then drives the tool over the TUs of
# this project (never over the fetched dependencies, which are third-party code
# with their own style).
#
# Usage:
#   scripts/tidy.sh                  every translation unit; this is the gate
#   scripts/tidy.sh --changed [ref]  only what the working tree touches, for the
#                                    edit-compile loop (ref defaults to HEAD)
#
# --changed is a shortcut, not a verdict: it selects the TUs whose own source
# changed plus the TUs that include a changed header directly. A header that is
# only reached through another header will not drag its dependents in, so the
# full run is still what the CI job executes.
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
while [ $# -gt 0 ]; do
    case $1 in
        --changed) only_changed=1 ;;
        --base)
            base=${2:?--base needs a git ref}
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

# The tests are part of the subject: they include the public headers, which is how
# a header-only library gets analysed at all. The build is part of it too, because
# the IDL fixtures are generated headers: analysing a tree that never generated
# them turns one missing include into a screen of cascade diagnostics.
cmake -S . -B "${BUILD_DIR}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DTINYRPC_BUILD_TESTS=ON \
    -DTINYRPC_CXX_COMPILER=gcc \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON >/dev/null || exit 1
cmake --build "${BUILD_DIR}" -j "$(nproc 2>/dev/null || echo 4)" >/dev/null || exit 1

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

if [ "${only_changed}" = 1 ]; then
    mapfile -t touched < <(
        {
            git diff --name-only "${base}"
            git status --porcelain | sed 's/^...//'
        } | sort -u
    )
    picked=()
    for unit in "${units[@]}"; do
        # The compile database stores absolute paths, git reports repository
        # relative ones; compare in the repository's terms.
        rel=${unit#"${PWD}"/}
        keep=0
        for path in "${touched[@]}"; do
            case ${path} in
                "${rel}")
                    keep=1
                    ;;
                include/*)
                    # Direct include only: one grep per header the tree touched,
                    # which is what the edit loop needs and cheap enough to run
                    # on every save.
                    if grep -q "tinyrpc/${path#include/}" "${unit}"; then
                        keep=1
                    fi
                    ;;
            esac
            [ "${keep}" -eq 1 ] && break
        done
        [ "${keep}" -eq 1 ] && picked+=("${unit}")
    done
    units=("${picked[@]}")
    if [ "${#units[@]}" -eq 0 ]; then
        echo "tidy: nothing to check, no translation unit is touched by the working tree"
        exit 0
    fi
fi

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
