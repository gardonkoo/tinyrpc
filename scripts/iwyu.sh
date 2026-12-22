#!/usr/bin/env bash
# Run include-what-you-use over the translation units this project builds.
#
# The check itself lives in scripts/iwyu_check.sh, which CMake puts in front of the
# compiler so every compile step is also an include audit. This script only decides
# what to compile: the whole tree, which is the gate, or the units this change can
# reach, which is what the pull request pass does.
#
# Usage:
#   scripts/iwyu.sh                     every translation unit; this is the gate
#   scripts/iwyu.sh --changed           what the working tree touches, for the
#                                       edit-compile loop and for the pull
#                                       request pass (base defaults to HEAD)
#   scripts/iwyu.sh --changed --base X  the same, measured against commit X
#
# --changed keeps a translation unit when its own source changed, when it includes
# a changed header, or when it reaches one through another header; the walk itself
# is scripts/changed_tus.py, shared with clang-tidy so both narrowed passes answer
# the same question the same way. A change to the build definition, the check set,
# the drivers or an IDL document re-aims every unit and falls back to the full
# pass, and every push to main takes the full pass -- that is the backstop for a
# header whose dependents the graph does not name.
#
# Environment:
#   IWYU_JOBS    parallel units (default: nproc, capped at 4)
#   BUILD_DIR    where the analysis tree lives (default: build/gcc/iwyu)
set -u

cd "$(dirname "${BASH_SOURCE[0]}")/.." || exit 2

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
            echo "iwyu: unknown argument: $1" >&2
            exit 2
            ;;
    esac
    shift
done

BUILD_DIR="${BUILD_DIR:-build/gcc/iwyu}"
default_jobs=$(nproc 2>/dev/null || echo 4)
[ "${default_jobs}" -gt 4 ] && default_jobs=4
JOBS="${IWYU_JOBS:-${default_jobs}}"

# The full pass is a build: one launcher per compile step, and the archive and the
# test binaries linked at the end, which is what makes a clean tree fail here for
# the same reasons a normal build would.
if [ "${only_changed}" -eq 0 ]; then
    exec bash scripts/build.sh iwyu
fi

# The narrowed pass needs the same tree the full one uses, because the compile
# database is what the driver replays and the launcher is what judges each unit.
# The generator target is built first: the IDL fixtures are generated headers, and
# analysing a tree that never generated them reports one missing include as a
# screen of cascade diagnostics.
cmake -S . -B "${BUILD_DIR}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DTINYRPC_BUILD_TESTS=ON \
    -DTINYRPC_CXX_COMPILER=gcc \
    -DTINYRPC_ENABLE_IWYU=ON \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON >/dev/null || exit 1
if ! cmake --build "${BUILD_DIR}" --target tinyrpc_idl_generated \
    -j "${JOBS}" >/dev/null 2>&1; then
    echo "iwyu: no generation target, falling back to the full build" >&2
    exec bash scripts/build.sh iwyu
fi

database="${BUILD_DIR}/compile_commands.json"
if [ ! -f "${database}" ]; then
    echo "iwyu: ${database} was not generated, falling back to the full build" >&2
    exec bash scripts/build.sh iwyu
fi

work=$(mktemp -d)
trap 'rm -rf "${work}"' EXIT

python3 scripts/changed_tus.py --base "${base}" --database "${database}" \
    --root . --commands-out "${work}/commands" >"${work}/units"
status=$?
case "${status}" in
    0) ;;
    11)
        echo "iwyu: nothing to check, no translation unit reaches what changed"
        exit 0
        ;;
    *)
        # 10 is a change that re-aims every unit, 2 is a question this driver could
        # not answer; both end in the pass that cannot be vacuous.
        exec bash scripts/build.sh iwyu
        ;;
esac
selected=$(wc -l <"${work}/units")
echo "iwyu: ${selected} unit(s) selected"

# One launcher per translation unit, each replaying the command the build would
# have run, so the flags, the mappings and the version gate are the build's own.
# Units are independent processes writing their own logs, which is where the
# parallelism comes from: include-what-you-use is single threaded.
cat >"${work}/run.sh" <<'RUN'
#!/usr/bin/env bash
unit=$1
command=$2
slot=$(printf '%s' "${unit}" | cksum | cut -d' ' -f1)
if output=$(bash -c "${command}" 2>&1); then
    :
else
    printf '%s\n' "${output}" >"${IWYU_OUT}/${slot}.log"
    printf '%s\n' "${unit}" >>"${IWYU_OUT}/failed.list"
fi
RUN
chmod +x "${work}/run.sh"

# The command list is NUL separated pairs (path, command): replaying it verbatim is
# what keeps the analysis identical to the one the full build performs.
export IWYU_OUT="${work}"
xargs -0 -n 2 -P "${JOBS}" "${work}/run.sh" <"${work}/commands"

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
    echo "iwyu: ${failed} translation unit(s) failed" >&2
    exit 1
fi
echo "iwyu: ${SECONDS}s, every selected unit clean"
