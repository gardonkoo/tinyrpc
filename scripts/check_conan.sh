#!/usr/bin/env bash
#
# Build Conan packages for every supported feature combination and consume each one the
# way a stranger with a `conanfile.txt` would. `conan create` alone only proves the
# recipe can be built; a package is worth what `find_package` can do with it, so this
# script also builds a small consumer against each package (both through Conan's
# CMakeDeps/CMakeToolchain generators and from a relocated install prefix) and runs it.
#
# Usage:
#   scripts/check_conan.sh [/path/to/conan] [--header-only True|False --compression True|False --tls True|False]
#
# With no selection arguments all 8 combinations of header-only x compression x tls are
# checked. With all three selection arguments only that combination is checked; CI uses
# that form to fan the combinations out over parallel jobs.
#
# Requires: conan >= 2, cmake, a C++17 compiler, python3 (Conan needs one), perl (to
# build the bundled OpenSSL sources).
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
consumer_src="${root}/scripts/conan-consumer"
header="${root}/include/tinyrpc/version.hpp"

fail() {
    echo "check_conan: $*" >&2
    exit 1
}

usage() {
    echo "usage: scripts/check_conan.sh [/path/to/conan] [--index 0..7 | --header-only True|False --compression True|False --tls True|False]" >&2
}

conan="conan"
header_only_arg=""
compression_arg=""
tls_arg=""
index_arg=""
while [ "$#" -gt 0 ]; do
    case "$1" in
        --header-only)
            [ "$#" -ge 2 ] || { usage; exit 2; }
            header_only_arg="$2"
            shift 2
            ;;
        --compression)
            [ "$#" -ge 2 ] || { usage; exit 2; }
            compression_arg="$2"
            shift 2
            ;;
        --tls)
            [ "$#" -ge 2 ] || { usage; exit 2; }
            tls_arg="$2"
            shift 2
            ;;
        --index)
            [ "$#" -ge 2 ] || { usage; exit 2; }
            index_arg="$2"
            shift 2
            ;;
        --help|-h)
            usage
            exit 0
            ;;
        -*)
            usage
            fail "unknown option: $1"
            ;;
        *)
            conan="$1"
            shift
            ;;
    esac
done

command -v "${conan}" >/dev/null 2>&1 || [ -x "${conan}" ] ||
    fail "${conan} is not on PATH; pass the binary as the first argument"
[ -f "${header}" ] || fail "missing ${header}"
[ -f "${consumer_src}/CMakeLists.txt" ] || fail "missing the consumer project"

normalize_bool() {
    local value
    value="$(printf '%s' "$1" | tr '[:upper:]' '[:lower:]')"
    case "${value}" in
        true|on|1|yes) printf 'True' ;;
        false|off|0|no) printf 'False' ;;
        *) fail "expected a boolean, got: $1" ;;
    esac
}

combos=()
if [ -n "${index_arg}" ]; then
    [ -z "${header_only_arg}${compression_arg}${tls_arg}" ] ||
        fail "--index cannot be combined with --header-only/--compression/--tls"
    case "${index_arg}" in
        [0-7]) ;;
        *) fail "--index expects 0..7, got: ${index_arg}" ;;
    esac
    # The list order is the one the CI matrix indexes: header-only outermost, tls
    # innermost, so index 7 is the fully enabled combination. Asking by index keeps one
    # definition of the sequence instead of a second copy of the flags in the workflow.
    for header_only in False True; do
        for compression in False True; do
            for tls in False True; do
                combos+=("${header_only} ${compression} ${tls}")
            done
        done
    done
    combos=("${combos[${index_arg}]}")
elif [ -n "${header_only_arg}${compression_arg}${tls_arg}" ]; then
    [ -n "${header_only_arg}" ] && [ -n "${compression_arg}" ] && [ -n "${tls_arg}" ] ||
        fail "--header-only, --compression and --tls must be supplied together"
    combos+=("$(normalize_bool "${header_only_arg}") $(normalize_bool "${compression_arg}") $(normalize_bool "${tls_arg}")")
else
    for header_only in False True; do
        for compression in False True; do
            for tls in False True; do
                combos+=("${header_only} ${compression} ${tls}")
            done
        done
    done
fi

is_windows() {
    case "$(uname -s)" in
        MINGW*|MSYS*|CYGWIN*) return 0 ;;
        *) return 1 ;;
    esac
}

native_path() {
    if is_windows && command -v cygpath >/dev/null 2>&1; then
        cygpath -m "$1"
    else
        printf '%s\n' "$1"
    fi
}

jobs="$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 2)"
root_native="$(native_path "${root}")"

# The version is read from the header rather than kept here: this script must not become
# a second place that knows the release number.
version="$(tr -d '\r' < "${header}" | sed -n 's/^#define TINYRPC_VERSION_MAJOR \([0-9][0-9]*\)$/\1/p').$(tr -d '\r' < "${header}" | sed -n 's/^#define TINYRPC_VERSION_MINOR \([0-9][0-9]*\)$/\1/p').$(tr -d '\r' < "${header}" | sed -n 's/^#define TINYRPC_VERSION_PATCH \([0-9][0-9]*\)$/\1/p')"
case "${version}" in
    [0-9]*.[0-9]*.[0-9]*) ;;
    *) fail "could not read a version out of ${header}" ;;
esac

work="$(mktemp -d)"
cleanup() { rm -rf "${work}"; }
trap cleanup EXIT

echo "check_conan: conan $("${conan}" --version | head -n 1)"
echo "check_conan: version ${version}"

# A profile is what decides the compiler Conan passes to CMake. Detecting one overwrites
# a default profile a developer may have tuned, so it only happens when there is none.
if ! "${conan}" profile path default >/dev/null 2>&1; then
    echo "check_conan: no default profile, detecting one"
    "${conan}" profile detect --force
fi

defaults="$("${conan}" inspect "${root_native}")"
printf '%s\n' "${defaults}" | grep -q 'header-only: False' ||
    fail "default header-only option is not False"
printf '%s\n' "${defaults}" | grep -q 'compression: True' ||
    fail "default compression option is not True"
printf '%s\n' "${defaults}" | grep -q 'tls: True' ||
    fail "default tls option is not True"

prepare_consumer() {
    local consumer="$1"
    local header_only="$2"
    local compression="$3"
    local tls="$4"
    mkdir -p "${consumer}"
    cp "${consumer_src}/CMakeLists.txt" "${consumer_src}/main.cpp" "${consumer}/"
    cat > "${consumer}/conanfile.txt" <<EOF
[requires]
tinyrpc/${version}

[options]
tinyrpc/*:header-only=${header_only}
tinyrpc/*:compression=${compression}
tinyrpc/*:tls=${tls}

[generators]
CMakeDeps
CMakeToolchain
EOF
}

package_root_for_build() {
    local build_dir="$1"
    local data_file
    # `<Pkg>_DIR` in the consumer's cache is the directory the config file was found in —
    # the generators folder here, not the package — so the package location is taken from
    # the data file CMakeDeps writes, which names the package folder directly. Parsing
    # Conan's own cache layout instead would break on the next Conan release; this file is
    # part of the CMakeDeps contract.
    data_file="$(find "${build_dir}" -name 'tinyrpc-*-data.cmake' -print -quit)"
    [ -n "${data_file}" ] || fail "no CMakeDeps data file for tinyrpc under ${build_dir}"
    sed -n 's/^set(tinyrpc_PACKAGE_FOLDER_[A-Z]* "\(.*\)")$/\1/p' "${data_file}" | head -n 1
}

find_consumer_binary() {
    local build_dir="$1"
    find "${build_dir}" -maxdepth 4 -type f \( -name 'consumer' -o -name 'consumer.exe' \) -print -quit
}

run_consumer() {
    local consumer="$1"
    local build_dir="$2"
    local header_only="$3"
    local compression="$4"
    local tls="$5"
    local use_conan_toolchain="$6"
    local prefix_value="$7"
    local binary output
    local consumer_native build_native
    consumer_native="$(native_path "${consumer}")"
    build_native="$(native_path "${build_dir}")"

    if [ "${use_conan_toolchain}" = "1" ]; then
        echo "check_conan: building the consumer at ${build_dir}"
        cmake -S "${consumer_native}" -B "${build_native}" \
            -DCMAKE_TOOLCHAIN_FILE="${build_native}/conan_toolchain.cmake" \
            -DCMAKE_PREFIX_PATH="${build_native}" \
            -DCMAKE_BUILD_TYPE=Release \
            -DTINYRPC_EXPECTED_VERSION="${version}" \
            -DTINYRPC_EXPECT_HEADER_ONLY="${header_only}" \
            -DTINYRPC_EXPECT_COMPRESSION="${compression}" \
            -DTINYRPC_EXPECT_TLS="${tls}" >/dev/null
    else
        echo "check_conan: consuming the relocated package at ${build_dir}"
        cmake -S "${consumer_native}" -B "${build_native}" \
            -DCMAKE_PREFIX_PATH="$(native_path "${prefix_value}")" \
            -DCMAKE_BUILD_TYPE=Release \
            -DTINYRPC_EXPECTED_VERSION="${version}" \
            -DTINYRPC_EXPECT_HEADER_ONLY="${header_only}" \
            -DTINYRPC_EXPECT_COMPRESSION="${compression}" \
            -DTINYRPC_EXPECT_TLS="${tls}" >/dev/null
    fi
    cmake --build "${build_native}" --config Release -j "${jobs}" >/dev/null
    binary="$(find_consumer_binary "${build_dir}")"
    [ -n "${binary}" ] || fail "consumer binary not found under ${build_dir}"
    output="$("${binary}")"
    echo "check_conan: consumer says: ${output}"
    local expect_header_only=0 expect_compression=0 expect_tls=0
    [ "${header_only}" = "True" ] && expect_header_only=1
    [ "${compression}" = "True" ] && expect_compression=3
    [ "${tls}" = "True" ] && expect_tls=2
    case "${output}" in
        *"tinyrpc ${version} (expected ${version}) header-only=${expect_header_only} compression=${expect_compression} tls=${expect_tls}"*) ;;
        *) fail "unexpected consumer output: ${output}" ;;
    esac
}

check_config_flag() {
    local package_root="$1"
    local name="$2"
    local expected="$3"
    grep -q "^set(tinyrpc_${name}_FOUND ${expected})$" \
        "${package_root}/lib/cmake/tinyrpc/tinyrpcConfig.cmake" ||
        fail "package config ${name} flag is not ${expected}"
}

assert_archive_present() {
    local package_root="$1"
    local base="$2"
    if [ -f "${package_root}/lib/lib${base}.a" ] || [ -f "${package_root}/lib/${base}.lib" ] ||
        [ -f "${package_root}/lib/lib${base}.lib" ]; then
        return 0
    fi
    fail "missing expected archive for ${base} under ${package_root}/lib"
}

assert_archive_absent() {
    local package_root="$1"
    local base="$2"
    if [ -f "${package_root}/lib/lib${base}.a" ] || [ -f "${package_root}/lib/${base}.lib" ] ||
        [ -f "${package_root}/lib/lib${base}.lib" ]; then
        fail "unexpected archive for ${base} under ${package_root}/lib"
    fi
}

check_package_common() {
    local package_root="$1"
    local header_only="$2"
    local compression="$3"
    local tls="$4"
    local expected_archives=0 actual_archives=0

    [ -f "${package_root}/include/tinyrpc/version.hpp" ] || fail "no headers in ${package_root}"
    [ -f "${package_root}/include/tinyrpc/tinyrpc.hpp" ] || fail "no public umbrella header in ${package_root}"
    [ -f "${package_root}/lib/cmake/tinyrpc/tinyrpcConfig.cmake" ] || fail "no CMake config in ${package_root}"
    [ -f "${package_root}/lib/cmake/tinyrpc/tinyrpcConfigVersion.cmake" ] ||
        fail "no CMake config version in ${package_root}"
    [ -f "${package_root}/licenses/LICENSE" ] || fail "no license in ${package_root}"
    [ -f "${package_root}/licenses/THIRD_PARTY_NOTICES.md" ] ||
        fail "no third-party notices under licenses/ in ${package_root}"
    [ -f "${package_root}/share/doc/tinyrpc/LICENSE" ] ||
        fail "no CMake-installed LICENSE in ${package_root}"
    [ -f "${package_root}/share/doc/tinyrpc/THIRD_PARTY_NOTICES.md" ] ||
        fail "no CMake-installed THIRD_PARTY_NOTICES.md in ${package_root}"
    grep -q "Apache License" "${package_root}/licenses/THIRD_PARTY_NOTICES.md" ||
        fail "the packaged third-party notices have no complete license texts"
    grep -q "MIT License" "${package_root}/licenses/LICENSE" ||
        fail "the packaged license is not the MIT license"
    grep -q "PACKAGE_VERSION \"${version}\"" "${package_root}/lib/cmake/tinyrpc/tinyrpcConfigVersion.cmake" ||
        fail "tinyrpcConfigVersion.cmake does not report ${version}"

    if [ "${compression}" = "True" ]; then
        check_config_flag "${package_root}" compression TRUE
        assert_archive_present "${package_root}" tinyrpc_compress
        expected_archives=$((expected_archives + 1))
    else
        check_config_flag "${package_root}" compression FALSE
        assert_archive_absent "${package_root}" tinyrpc_compress
    fi
    if [ "${tls}" = "True" ]; then
        check_config_flag "${package_root}" tls TRUE
        check_config_flag "${package_root}" tls_openssl TRUE
        check_config_flag "${package_root}" tls_mbedtls TRUE
        for base in tinyrpc_tls tinyrpc_tls_openssl tinyrpc_tls_mbedtls; do
            assert_archive_present "${package_root}" "${base}"
            expected_archives=$((expected_archives + 1))
        done
    else
        check_config_flag "${package_root}" tls FALSE
        check_config_flag "${package_root}" tls_openssl FALSE
        check_config_flag "${package_root}" tls_mbedtls FALSE
        for base in tinyrpc_tls tinyrpc_tls_openssl tinyrpc_tls_mbedtls; do
            assert_archive_absent "${package_root}" "${base}"
        done
    fi

    if [ "${header_only}" = "True" ]; then
        assert_archive_absent "${package_root}" tinyrpc
        grep -q "TINYRPC_HEADER_ONLY=1" "${package_root}/lib/cmake/tinyrpc/tinyrpcTargets.cmake" ||
            fail "header-only CMake target does not carry TINYRPC_HEADER_ONLY=1"
    else
        assert_archive_present "${package_root}" tinyrpc
        expected_archives=$((expected_archives + 1))
        if grep -q "TINYRPC_HEADER_ONLY=1" "${package_root}/lib/cmake/tinyrpc/tinyrpcTargets.cmake"; then
            fail "compiled-core package target unexpectedly carries TINYRPC_HEADER_ONLY=1"
        fi
    fi

    if [ -d "${package_root}/lib" ]; then
        actual_archives="$(find "${package_root}/lib" -maxdepth 1 -type f \
            \( -name '*.a' -o -name '*.lib' \) -print | wc -l | tr -d ' ')"
    fi
    if [ "${actual_archives}" -ne "${expected_archives}" ]; then
        fail "unexpected archive set under ${package_root}/lib: expected ${expected_archives}, found ${actual_archives}"
    fi

    if [ "${compression}" = "True" ] || [ "${tls}" = "True" ]; then
        if ! find "${package_root}/lib/tinyrpc/vendor" -type f \
            \( -name '*.a' -o -name '*.lib' \) -print -quit 2>/dev/null | grep -q .; then
            fail "component package has no vendored libraries under ${package_root}/lib/tinyrpc/vendor"
        fi
    else
        if [ -d "${package_root}/lib/tinyrpc/vendor" ] && find "${package_root}/lib/tinyrpc/vendor" -type f \
            \( -name '*.a' -o -name '*.lib' \) -print -quit | grep -q .; then
            fail "core-only package unexpectedly ships vendored libraries"
        fi
    fi
}

run_combination() {
    local header_only="$1"
    local compression="$2"
    local tls="$3"
    local label="header-only=${header_only}, compression=${compression}, tls=${tls}"
    local consumer package_root relocated

    echo "check_conan: creating tinyrpc/${version} (${label})"
    "${conan}" create "${root_native}" --build=missing \
        -o "tinyrpc/*:header-only=${header_only}" \
        -o "tinyrpc/*:compression=${compression}" \
        -o "tinyrpc/*:tls=${tls}"

    if [ "${header_only}" = "True" ] && [ "${compression}" = "False" ] && [ "${tls}" = "False" ]; then
        # The settings are cleared for a pure header-only binary, so the Debug configure
        # below resolves to the same package id and reuses the package just created.
        local debug_output
        debug_output="$("${conan}" create "${root_native}" --build=missing -s build_type=Debug \
            -o "tinyrpc/*:header-only=True" \
            -o "tinyrpc/*:compression=False" \
            -o "tinyrpc/*:tls=False" 2>&1)"
        case "${debug_output}" in
            *"Already installed"*) ;;
            *) fail "pure header-only package id changed across build_type" ;;
        esac
    fi

    consumer="${work}/consumer-${header_only}-${compression}-${tls}"
    prepare_consumer "${consumer}" "${header_only}" "${compression}" "${tls}"
    "${conan}" install "${consumer}" \
        --output-folder="$(native_path "${consumer}/build")" \
        --build=missing
    run_consumer "${consumer}" "${consumer}/build" "${header_only}" "${compression}" "${tls}" 1 ""
    package_root="$(package_root_for_build "${consumer}/build")"
    [ -n "${package_root}" ] || fail "could not locate the package folder for (${label})"
    check_package_common "${package_root}" "${header_only}" "${compression}" "${tls}"

    relocated="${work}/relocated-${header_only}-${compression}-${tls}"
    cp -a "${package_root}" "${relocated}"
    run_consumer "${consumer}" "${work}/consumer-relocated-${header_only}-${compression}-${tls}" \
        "${header_only}" "${compression}" "${tls}" 0 "${relocated}"

    echo "check_conan: tinyrpc/${version} (${label}) packages and consumes"
}

for combo in "${combos[@]}"; do
    read -r header_only compression tls <<<"${combo}"
    run_combination "${header_only}" "${compression}" "${tls}"
done

echo "check_conan: tinyrpc/${version} checked ${#combos[@]} feature combination(s)"