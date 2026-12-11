#!/usr/bin/env bash
# Compile every public header on its own.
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

total=0
for header in $(git ls-files "${HEADER_DIR}/**/*.hpp"); do
    total=$((total + 1))
    unit="${work}/t.cpp"
    printf '#include "%s"\n' "${header#${HEADER_DIR}/}" > "${unit}"
    if ! "${CXX}" "${flags[@]}" "${unit}" > "${log}" 2>&1; then
        echo "headers: ${header} does not compile on its own" >&2
        cat "${log}" >&2
        exit 1
    fi
done

echo "headers: ${total} public headers compile on their own"
