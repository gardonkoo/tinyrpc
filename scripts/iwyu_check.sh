#!/usr/bin/env bash
# Compiler launcher that runs include-what-you-use before the real compile and
# fails the build when a translation unit includes a header it never uses.
#
# CMake invokes this as `<launcher> <compiler> <args...>` for every compile and
# link step of the targets that opt in. Only compile steps (`-c`) are analysed;
# a link step is passed straight through.
#
# Environment:
#   IWYU_BIN            the include-what-you-use binary (default: PATH)
#   IWYU_MAPPING_DIR    directory holding the mapping files IWYU ships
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
if [ -z "${IWYU_BIN}" ]; then
    IWYU_BIN="$(command -v include-what-you-use || true)"
fi
if [ -z "${IWYU_BIN}" ]; then
    echo "iwyu: include-what-you-use not found (set IWYU_BIN)" >&2
    exit 2
fi

# The mapping set is not the only thing that decides what this gate reports: a
# newer include-what-you-use still ships gcc.stl.headers.imp and gcc.symbols.imp
# while judging by a rule book the tree has never been measured against, so the
# file checks below cannot catch it. Ubuntu 24.04 packages the 0.21 line, which is
# what ci.yml installs, so another line is refused here rather than analysed with.
expected_series=0.21
reported_version="$("${IWYU_BIN}" --version 2>/dev/null |
    sed -n 's/^include-what-you-use \([0-9][0-9.]*\).*$/\1/p' | head -1)"
case "${reported_version}" in
    "${expected_series}" | "${expected_series}".*) ;;
    *)
        echo "iwyu: ${IWYU_BIN} is not the ${expected_series} line this gate is measured against" >&2
        echo "iwyu: it reports: ${reported_version:-<no version>}" >&2
        echo "iwyu: Ubuntu 24.04 packages 0.21 as iwyu; point IWYU_BIN at that binary" >&2
        exit 2
        ;;
esac

if [ -z "${IWYU_MAPPING_DIR:-}" ]; then
    IWYU_MAPPING_DIR="$(cd "$(dirname "${IWYU_BIN}")/../share/include-what-you-use" 2>/dev/null && pwd || true)"
fi
# Where clang keeps stddef.h is a property of the clang install, not of the
# distribution, so ask clang itself; the glob covers a box that has only LLVM
# packages and no clang driver.
if [ -z "${IWYU_RESOURCE_DIR:-}" ]; then
    IWYU_RESOURCE_DIR="$(clang -print-resource-dir 2>/dev/null || true)"
fi
if [ -z "${IWYU_RESOURCE_DIR:-}" ]; then
    IWYU_RESOURCE_DIR="$(ls -d /usr/lib/llvm-*/lib/clang/*/ /usr/lib/clang/*/ 2>/dev/null | tail -1)"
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
#
# The gcc mapping set is what makes a clang based tool judge a libstdc++ build
# correctly, and it is also the flag that keeps the verdict stable across IWYU
# releases: without it IWYU falls back to mappings that assume libc++, so the
# gate would report removals the 0.21 line never reports. A missing mapping set
# is therefore a configuration error, not a reason to analyse with a different
# rule book.
#
# All four shipped files are needed, not just the two STL ones: gcc.libc.imp is
# what maps the libc internals (`<asm/errno.h>` and friends) onto `<errno.h>`, and
# stl.c.headers.imp is what stops the tool rewriting `<cstdint>` as `<stdint.h>`
# for a unit that already includes the C++ spelling. The last file is this
# repository's own: it maps the internals libstdc++ 13 introduced to their public
# homes, which the 0.21 set predates. See scripts/iwyu.libstdcxx.imp.
for mapping in gcc.stl.headers.imp gcc.symbols.imp gcc.libc.imp stl.c.headers.imp; do
    if [ ! -f "${IWYU_MAPPING_DIR}/${mapping}" ]; then
        echo "iwyu: ${IWYU_MAPPING_DIR}/${mapping} is missing" >&2
        echo "iwyu: this gate needs the mapping set shipped by include-what-you-use 0.21 (clang 17)" >&2
        exit 2
    fi
done
project_mappings="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/iwyu.libstdcxx.imp"
if [ ! -f "${project_mappings}" ]; then
    echo "iwyu: ${project_mappings} is missing" >&2
    exit 2
fi

iwyu_flags=(-Xiwyu --no_default_mappings
    -Xiwyu "--mapping_file=${IWYU_MAPPING_DIR}/gcc.stl.headers.imp"
    -Xiwyu "--mapping_file=${IWYU_MAPPING_DIR}/gcc.symbols.imp"
    -Xiwyu "--mapping_file=${IWYU_MAPPING_DIR}/gcc.libc.imp"
    -Xiwyu "--mapping_file=${IWYU_MAPPING_DIR}/stl.c.headers.imp"
    -Xiwyu "--mapping_file=${project_mappings}")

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

# IWYU names a file the way it was given on the command line, and CMake hands the
# launcher absolute paths while a hand run usually does not, so accept both forms.
if awk -v src="${source_file}" -v src_abs="${source_abs}" '
    / should remove these lines:$/ { cur = $0; sub(/ should remove these lines:$/, "", cur) }
    /^- #include/ { if (cur == src || cur == src_abs) { found = 1 } }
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
