#!/usr/bin/env bash
# Fetches include-what-you-use (plus the libclang it links against) into the
# build tree, so the unused-include gate works without root.
#
# The three packages are pinned by version and SHA256. Any failure -- download,
# checksum, extraction -- exits non-zero, and CMake turns that into a configure
# error. There is no silent fallback: a build that asked for the gate either
# gets it or does not start.
#
# Usage: scripts/fetch_iwyu.sh --dest <dir>
set -u

DEST=""
while [ $# -gt 0 ]; do
    case "$1" in
        --dest) DEST="${2:-}"; shift 2 ;;
        *) echo "fetch_iwyu: unknown argument $1" >&2; exit 2 ;;
    esac
done
if [ -z "${DEST}" ]; then
    echo "fetch_iwyu: --dest is required" >&2
    exit 2
fi

BASE_URL="${IWYU_DEB_BASE_URL:-http://archive.ubuntu.com/ubuntu/pool}"

# name|url|sha256
PACKAGES="
iwyu_8.21-1build2_amd64.deb|${BASE_URL}/universe/i/iwyu/iwyu_8.21-1build2_amd64.deb|a9f1c2c8e0e48e2f121368c17e4163141ab0a69347416e781883a3fe8bc03534
libclang-cpp17t64_17.0.6-9ubuntu1_amd64.deb|${BASE_URL}/universe/l/llvm-toolchain-17/libclang-cpp17t64_17.0.6-9ubuntu1_amd64.deb|abb9c4ad27251c3776c8e469cfbe2bddb3072bcfb2b9545d4ce40fcb5fe0b970
libllvm17t64_17.0.6-9ubuntu1_amd64.deb|${BASE_URL}/main/l/llvm-toolchain-17/libllvm17t64_17.0.6-9ubuntu1_amd64.deb|1863b5459ca4a6691f5e039e76157f074ee08b48176267642ee4dfea065f5db4
"

BIN="${DEST}/usr/bin/include-what-you-use"
if [ -x "${BIN}" ] && [ -f "${DEST}/.complete" ]; then
    echo "${BIN}"
    exit 0
fi

mkdir -p "${DEST}/packages" || exit 1

fetch() {
    file="$1"
    url="$2"
    expected="$3"
    out="${DEST}/packages/${file}"
    if [ -f "${out}" ] && echo "${expected}  ${out}" | sha256sum -c --status - 2>/dev/null; then
        return 0
    fi
    rm -f "${out}"
    if command -v curl >/dev/null 2>&1; then
        curl -fsSL --retry 2 --connect-timeout 15 -o "${out}" "${url}" || return 1
    elif command -v wget >/dev/null 2>&1; then
        wget -q -O "${out}" "${url}" || return 1
    else
        echo "fetch_iwyu: neither curl nor wget is available" >&2
        return 1
    fi
    actual="$(sha256sum "${out}" | cut -d' ' -f1)"
    if [ "${actual}" != "${expected}" ]; then
        echo "fetch_iwyu: checksum mismatch for ${file}" >&2
        echo "  expected ${expected}" >&2
        echo "  actual   ${actual}" >&2
        rm -f "${out}"
        return 1
    fi
}

echo "${PACKAGES}" | while IFS='|' read -r file url sha; do
    [ -z "${file}" ] && continue
    echo "fetch_iwyu: ${file}" >&2
    fetch "${file}" "${url}" "${sha}" || exit 1
done || exit 1

for deb in "${DEST}"/packages/*.deb; do
    [ -f "${deb}" ] || { echo "fetch_iwyu: no packages downloaded" >&2; exit 1; }
    dpkg-deb -x "${deb}" "${DEST}" || { echo "fetch_iwyu: cannot extract ${deb}" >&2; exit 1; }
done

if [ ! -x "${BIN}" ]; then
    echo "fetch_iwyu: ${BIN} missing after extraction" >&2
    exit 1
fi
: > "${DEST}/.complete"
echo "${BIN}"
