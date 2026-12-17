#!/usr/bin/env bash
# Validate cmake/headers.txt boundaries and compile every header on its own.
#
# A header-only library is consumed by including one header, so "the tests build"
# does not prove "the header compiles": the tests include the headers in an order
# that hides a missing include or a forward declaration that is not enough. This
# gate includes each header as the first and only include of a translation unit,
# with the warnings the project builds with, and fails on the first one that does
# not stand alone.
#
# Usage:
#   scripts/check_headers.sh                     # CXX, or g++ when unset
#   scripts/check_headers.sh --toolchain clang   # one header set, both compilers
#
# Environment:
#   CXX        compiler to use (default: g++)
#   HEADER_DIR the tree to walk (default: include)
set -u

cd "$(dirname "${BASH_SOURCE[0]}")/.." || exit 2

CXX="${CXX:-g++}"
HEADER_DIR="${HEADER_DIR:-include}"

while [ $# -gt 0 ]; do
    case "$1" in
        --toolchain)
            case "${2:-}" in
                gcc) CXX=g++ ;;
                clang) CXX=clang++ ;;
                *)
                    echo "unknown toolchain: ${2:-} (use gcc or clang)" >&2
                    exit 2
                    ;;
            esac
            shift 2
            ;;
        *)
            echo "unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

if ! command -v "${CXX}" >/dev/null 2>&1; then
    echo "headers: ${CXX} not found (set CXX)" >&2
    exit 2
fi

work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

flags=(-std=c++17 -fsyntax-only -Wall -Wextra -Wpedantic -Werror
    -I "${HEADER_DIR}")
log="${work}/log"

# Validate the manifest and compile every header named there on its own, then
# compile the public umbrella in header-only mode. The manifest is the source of
# truth: a new header that was not added there is rejected by the shared manifest
# check and by CMake configure as well.
manifest="cmake/headers.txt"
[ -f "${manifest}" ] || { echo "headers: missing ${manifest}" >&2; exit 2; }
if ! bash scripts/check_headers_manifest.sh --manifest "${manifest}" --include-dir "${HEADER_DIR}"; then
    exit 1
fi

total=0
while read -r visibility header; do
    visibility="${visibility//$'\r'/}"
    header="${header//$'\r'/}"
    [ -n "${visibility}" ] || continue
    case "${visibility}" in
        \#*) continue ;;
        public|internal) ;;
        *)
            echo "headers: malformed manifest line: ${visibility} ${header}" >&2
            exit 2
            ;;
    esac
    [ -n "${header}" ] || { echo "headers: missing path in manifest" >&2; exit 2; }
    [ -f "${HEADER_DIR}/${header}" ] || {
        echo "headers: manifest lists ${header}, which is missing from ${HEADER_DIR}" >&2
        exit 1
    }
    total=$((total + 1))
    unit="${work}/t.cpp"
    printf '#include "%s"\n' "${header}" > "${unit}"
    if ! "${CXX}" "${flags[@]}" "${unit}" > "${log}" 2>&1; then
        echo "headers: ${header} does not compile on its own" >&2
        cat "${log}" >&2
        exit 1
    fi
done < "${manifest}"

umbrella="${work}/umbrella_header_only.cpp"
printf '#include "tinyrpc/tinyrpc.hpp"\nint main() { return 0; }\n' > "${umbrella}"
if ! "${CXX}" "${flags[@]}" -DTINYRPC_HEADER_ONLY=1 "${umbrella}" > "${log}" 2>&1; then
    echo "headers: tinyrpc/tinyrpc.hpp does not compile in header-only mode" >&2
    cat "${log}" >&2
    exit 1
fi

echo "headers: ${total} manifest headers compile on their own and the umbrella compiles header-only"
