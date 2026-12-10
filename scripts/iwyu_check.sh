#!/usr/bin/env bash
# Compiler launcher that runs include-what-you-use before the real compile and
# fails the build when a translation unit includes a header it never uses.
#
# CMake invokes this as `<launcher> <compiler> <args...>` for every compile and
# link step of the targets that opt in. Only compile steps (`-c`) are analysed;
# a link step is passed straight through.
#
# Environment:
#   IWYU_BIN            the include-what-you-use binary (default: a local
#                       install under $HOME/.local/iwyu, else PATH)
#   IWYU_MAPPING_DIR    directory holding gcc.stl.headers.imp
#   IWYU_RESOURCE_DIR   clang resource directory providing stddef.h and friends
set -u

compiler="${1:-}"
if [ -z "${compiler}" ]; then
    echo "iwyu: no compiler passed to the launcher" >&2
    exit 2
fi
shift

is_compile=0
for arg in "$@"; do
    [ "${arg}" = "-c" ] && is_compile=1
done
if [ "${is_compile}" -eq 0 ]; then
    exec "${compiler}" "$@"
fi

IWYU_BIN="${IWYU_BIN:-}"
if [ -z "${IWYU_BIN}" ] && [ -x "${HOME}/.local/iwyu/usr/bin/include-what-you-use" ]; then
    IWYU_BIN="${HOME}/.local/iwyu/usr/bin/include-what-you-use"
fi
if [ -z "${IWYU_BIN}" ]; then
    IWYU_BIN="$(command -v include-what-you-use || true)"
fi
if [ -z "${IWYU_BIN}" ]; then
    echo "iwyu: include-what-you-use not found (set IWYU_BIN)" >&2
    exit 2
fi

# A user-local install (dpkg -x into $HOME) keeps its libclang next to the
# binary; make sure the loader can see it.
if [ -d "$(dirname "${IWYU_BIN}")/../lib/x86_64-linux-gnu" ]; then
    LD_LIBRARY_PATH="$(cd "$(dirname "${IWYU_BIN}")/../lib/x86_64-linux-gnu" && pwd)${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"
    export LD_LIBRARY_PATH
fi

if [ -z "${IWYU_MAPPING_DIR:-}" ]; then
    IWYU_MAPPING_DIR="$(cd "$(dirname "${IWYU_BIN}")/../share/include-what-you-use" 2>/dev/null && pwd || true)"
fi
if [ -z "${IWYU_RESOURCE_DIR:-}" ]; then
    IWYU_RESOURCE_DIR="$(ls -d /usr/lib/llvm-*/lib/clang/*/ 2>/dev/null | tail -1)"
fi
if [ -z "${IWYU_RESOURCE_DIR}" ] || [ ! -f "${IWYU_RESOURCE_DIR}/include/stddef.h" ]; then
    echo "iwyu: no clang resource directory (set IWYU_RESOURCE_DIR)" >&2
    exit 2
fi

# Reuse the compile flags, minus the ones that only make sense when producing an
# object file, and minus GCC-only warning switches clang would reject.
args=()
skip_next=0
for arg in "$@"; do
    if [ "${skip_next}" -eq 1 ]; then
        skip_next=0
        continue
    fi
    case "${arg}" in
        -c|-MD|-MMD) continue ;;
        -o|-MT|-MF) skip_next=1; continue ;;
        -Werror|-Werror=*|-Wno-error=*) continue ;;
    esac
    args+=("${arg}")
done

# Only the translation unit itself is judged. IWYU's view of a header is the
# view from one instantiation; for a header-only library that yields removals
# which do not compile (a type named only in a template signature looks unused),
# so headers are checked through the sources that include them.
iwyu_flags=(-Xiwyu --no_default_mappings)
if [ -n "${IWYU_MAPPING_DIR}" ] && [ -f "${IWYU_MAPPING_DIR}/gcc.stl.headers.imp" ]; then
    iwyu_flags+=(-Xiwyu --mapping_file="${IWYU_MAPPING_DIR}/gcc.stl.headers.imp")
fi
if [ -n "${IWYU_MAPPING_DIR}" ] && [ -f "${IWYU_MAPPING_DIR}/gcc.symbols.imp" ]; then
    iwyu_flags+=(-Xiwyu --mapping_file="${IWYU_MAPPING_DIR}/gcc.symbols.imp")
fi

report="$(mktemp)"
trap 'rm -f "${report}"' EXIT

"${IWYU_BIN}" "${iwyu_flags[@]}" -resource-dir="${IWYU_RESOURCE_DIR}" \
    -fsyntax-only "${args[@]}" >"${report}" 2>&1
status=$?
cat "${report}"

# Judge only the translation unit itself: IWYU also prints a block for the
# headers it treats as associated, and for a header-only library those blocks
# suggest forward declarations that break the public header. A removal is fatal
# only when it names the source file being compiled.
source_file=""
for arg in "$@"; do
    case "${arg}" in
        *.cpp|*.cc|*.cxx) source_file="${arg}" ;;
    esac
done
source_abs="$(cd "$(dirname "${source_file}")" && pwd)/$(basename "${source_file}")"

if awk -v src="${source_abs}" '
    / should remove these lines:$/ { cur = $0; sub(/ should remove these lines:$/, "", cur) }
    /^- #include/ { if (cur == src) { found = 1 } }
    END { exit found ? 0 : 1 }
' "${report}"; then
    echo "iwyu: ${source_file} includes a header it never uses (see above)" >&2
    exit 1
fi
if [ "${status}" -ne 0 ]; then
    echo "iwyu: analysis failed" >&2
    exit "${status}"
fi

exec "${compiler}" "$@"
