#!/usr/bin/env bash
# Validate the header manifest, its visibility/path rules, and the public umbrella.
#
# Rules:
#   * public headers are consumer API and must not live under internal/ or detail/;
#   * internal headers must live under an internal/ or detail/ directory;
#   * every header under include/tinyrpc/ must appear in the manifest;
#   * tinyrpc/tinyrpc.hpp must include every other public header and no internal one.
#
# Usage:
#   scripts/check_headers_manifest.sh
#   scripts/check_headers_manifest.sh --manifest FILE --include-dir DIR
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
manifest="${root}/cmake/headers.txt"
include_dir="${root}/include"
umbrella=""

while [ $# -gt 0 ]; do
    case "$1" in
        --manifest)
            [ $# -ge 2 ] || { echo "check_headers_manifest: --manifest needs a path" >&2; exit 2; }
            manifest="$2"
            shift 2
            ;;
        --include-dir)
            [ $# -ge 2 ] || { echo "check_headers_manifest: --include-dir needs a path" >&2; exit 2; }
            include_dir="$2"
            shift 2
            ;;
        --umbrella)
            [ $# -ge 2 ] || { echo "check_headers_manifest: --umbrella needs a path" >&2; exit 2; }
            umbrella="$2"
            shift 2
            ;;
        *)
            echo "check_headers_manifest: unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

umbrella="${umbrella:-${include_dir}/tinyrpc/tinyrpc.hpp}"

fail() {
    echo "check_headers_manifest: $*" >&2
    exit 1
}

[ -f "${manifest}" ] || fail "missing ${manifest}"
[ -d "${include_dir}" ] || fail "missing include directory ${include_dir}"
[ -f "${umbrella}" ] || fail "missing umbrella header ${umbrella}"

nl=$'\n'
manifest_headers=""
public_headers=""
internal_headers=""
public_count=0
internal_count=0

in_list() {
    local needle="$1"
    local haystack="$2"
    case "${nl}${haystack}${nl}" in
        *"${nl}${needle}${nl}"*) return 0 ;;
        *) return 1 ;;
    esac
}

while IFS= read -r raw_line || [ -n "${raw_line}" ]; do
    line="${raw_line%$'\r'}"
    [ -n "${line}" ] || continue
    case "${line}" in
        \#*) continue ;;
    esac
    read -r visibility header extra <<< "${line}"
    if [ -n "${extra:-}" ]; then
        fail "malformed manifest line: ${line}"
    fi
    case "${visibility}" in
        public|internal) ;;
        *) fail "malformed manifest line: ${line}" ;;
    esac
    [ -n "${header:-}" ] || fail "malformed manifest line: ${line}"
    case "${header}" in
        tinyrpc/*) ;;
        *) fail "manifest header must be relative to include/ under tinyrpc/: ${header}" ;;
    esac
    case "/${header}" in
        */../*|*/./*|*//*)
            fail "manifest header path must be normalized: ${header}"
            ;;
    esac
    case "${header}" in
        *.hpp|*.h) ;;
        *) fail "manifest header must have a .hpp or .h suffix: ${header}" ;;
    esac
    if in_list "${header}" "${manifest_headers}"; then
        fail "duplicate manifest entry: ${header}"
    fi
    [ -f "${include_dir}/${header}" ] || fail "manifest lists ${header}, which is missing from ${include_dir}"

    case "${header}" in
        */internal/*|*/detail/*)
            if [ "${visibility}" = "public" ]; then
                fail "public header ${header} must not live under internal/ or detail/"
            fi
            ;;
        *)
            if [ "${visibility}" = "internal" ]; then
                fail "internal header ${header} must live under internal/ or detail/"
            fi
            ;;
    esac

    manifest_headers="${manifest_headers}${manifest_headers:+${nl}}${header}"
    if [ "${visibility}" = "public" ]; then
        public_headers="${public_headers}${public_headers:+${nl}}${header}"
        public_count=$((public_count + 1))
    else
        internal_headers="${internal_headers}${internal_headers:+${nl}}${header}"
        internal_count=$((internal_count + 1))
    fi
done < "${manifest}"

if ! in_list "tinyrpc/tinyrpc.hpp" "${public_headers}"; then
    fail "manifest must list tinyrpc/tinyrpc.hpp as public"
fi

while IFS= read -r disk_file; do
    rel="${disk_file#"${include_dir}/"}"
    if ! in_list "${rel}" "${manifest_headers}"; then
        fail "include/${rel} is missing from the header manifest"
    fi
done < <(find "${include_dir}/tinyrpc" -type f \( -name '*.hpp' -o -name '*.h' \) | LC_ALL=C sort)

umbrella_headers=""
while IFS= read -r include_line || [ -n "${include_line}" ]; do
    included="$(printf '%s\n' "${include_line}" |
        sed -E 's/^[[:space:]]*#include[[:space:]]+"([^"]+)".*/\1/')"
    [ -n "${included}" ] || continue
    if ! in_list "${included}" "${manifest_headers}"; then
        fail "umbrella includes ${included}, which is missing from the manifest"
    fi
    if in_list "${included}" "${internal_headers}"; then
        fail "umbrella must not include internal header ${included}"
    fi
    if in_list "${included}" "${umbrella_headers}"; then
        fail "umbrella includes ${included} more than once"
    fi
    umbrella_headers="${umbrella_headers}${umbrella_headers:+${nl}}${included}"
done < <(grep -E '^[[:space:]]*#include[[:space:]]+"tinyrpc/[^"]+"' "${umbrella}" || true)

while IFS= read -r header; do
    [ -n "${header}" ] || continue
    [ "${header}" = "tinyrpc/tinyrpc.hpp" ] && continue
    if ! in_list "${header}" "${umbrella_headers}"; then
        fail "umbrella misses public header ${header}"
    fi
done <<< "${public_headers}"

echo "check_headers_manifest: ${public_count} public and ${internal_count} internal headers satisfy path and umbrella boundaries"