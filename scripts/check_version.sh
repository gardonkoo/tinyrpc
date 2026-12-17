#!/usr/bin/env bash
#
# Fails when the three places a version shows up disagree.
#
# The number is written once, in include/tinyrpc/version.hpp. CMake reads it from
# there, so the installed package report cannot drift from the headers. What is left
# is the changelog (a human edits it by hand) and the release tag (a human types it),
# and those two are exactly the places a release gets the wrong number. This script is
# the check, called by CI on every push and by hand before tagging.
#
# It reads files; it does not configure or build anything.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
header="${root}/include/tinyrpc/version.hpp"
changelog="${root}/CHANGELOG.md"

fail() {
    echo "check_version: $*" >&2
    exit 1
}

# Reads one macro. The trailing guard keeps a hand edited line such as
# `#define TINYRPC_VERSION_MAJOR 0 // bumped` from being read as 0.
read_macro() {
    local name="$1"
    local value
    value="$(grep -E "^#define ${name} [0-9]+$" "${header}" | head -n 1 | awk '{print $3}')"
    if [ -z "${value}" ]; then
        fail "${header} does not define ${name} as a plain number on its own line"
    fi
    printf '%s' "${value}"
}

[ -f "${header}" ] || fail "missing ${header}"
[ -f "${changelog}" ] || fail "missing ${changelog}"

major="$(read_macro TINYRPC_VERSION_MAJOR)"
minor="$(read_macro TINYRPC_VERSION_MINOR)"
patch="$(read_macro TINYRPC_VERSION_PATCH)"
version="${major}.${minor}.${patch}"

# The derived string has to spell the same thing; it is built by the preprocessor, so
# the only way it goes wrong is somebody writing a number into the stringify by hand.
if ! grep -q 'TINYRPC_DETAIL_STRINGIFY(TINYRPC_VERSION_MAJOR)' "${header}"; then
    fail "TINYRPC_VERSION_STRING is no longer derived from the numbers"
fi

# CMake must still take the version from the header rather than from a literal: a
# hardcoded `VERSION x.y.z` in project() is the drift this whole file exists to stop.
if ! grep -q 'VERSION "${_tinyrpc_version}"' "${root}/CMakeLists.txt"; then
    fail "CMakeLists.txt no longer takes PROJECT_VERSION from ${header}"
fi

# The newest released section of the changelog, skipping `## [Unreleased]`.
released="$(grep -E '^## \[[0-9]+\.[0-9]+\.[0-9]+\]' "${changelog}" | head -n 1 | sed -E 's/^## \[([^]]+)\].*/\1/')"
if [ -z "${released}" ]; then
    fail "${changelog} has no released section yet (expected '## [x.y.z] - YYYY-MM-DD')"
fi
if [ "${released}" != "${version}" ]; then
    fail "headers say ${version} but the newest changelog section is ${released}"
fi

# A dated heading is what makes a release identifiable later; an undated one rots.
if ! grep -qE "^## \[${version}\] - [0-9]{4}-[0-9]{2}-[0-9]{2}$" "${changelog}"; then
    fail "the ${version} section of ${changelog} needs a 'YYYY-MM-DD' date"
fi

# The tag is only comparable when HEAD carries one: on a normal push there is nothing
# to check, and on a pull request the merge commit is not tagged at all.
tag=""
if tag="$(git -C "${root}" describe --tags --exact-match 2>/dev/null)"; then
    if [ "${tag}" != "v${version}" ]; then
        fail "HEAD is tagged ${tag} but the headers say ${version}"
    fi
    echo "check_version: tag ${tag} matches the headers"
else
    tag=""
fi

# Packaging metadata is another place the release number can drift; keep it on the
# same gate so a CI run fails before a package is built from disagreeing metadata.
bash "${root}/scripts/check_packaging_metadata.sh"

echo "check_version: ${version} (headers, CMake, packaging metadata and changelog agree${tag:+, tag ${tag}})"
