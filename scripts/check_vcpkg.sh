#!/usr/bin/env bash
# Install the overlay port with vcpkg and consume packages from separate projects.
#
# Usage:
#   scripts/check_vcpkg.sh <vcpkg-root> [--default-features]
#   scripts/check_vcpkg.sh <vcpkg-root> --header-only True|False --compression True|False --tls True|False
#
# With no selection argument all 8 feature combinations are checked, plus the default
# feature set. `--default-features` checks only the classic default install. Passing all
# three selection arguments checks one explicit manifest combination; CI uses that form
# to fan the combinations out over parallel jobs.
#
# Every package is installed into a throwaway prefix, moved before consumption so export
# files cannot bake in the original path, and consumed by a CMake project using the
# vcpkg toolchain.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
header="${root}/include/tinyrpc/version.hpp"
consumer_src="${root}/scripts/conan-consumer"

fail() {
    echo "check_vcpkg: $*" >&2
    exit 1
}

usage() {
    echo "usage: scripts/check_vcpkg.sh <vcpkg-root> [--default-features | --index 0..7 | --header-only True|False --compression True|False --tls True|False]" >&2
}

mode="all"
header_only_arg=""
compression_arg=""
tls_arg=""
index_arg=""
vcpkg_root="${VCPKG_ROOT:-}"
while [ "$#" -gt 0 ]; do
    case "$1" in
        --default-features)
            [ "${mode}" != "index" ] ||
                fail "--default-features and --index are mutually exclusive"
            mode="default"
            shift
            ;;
        --index)
            [ "$#" -ge 2 ] || { usage; exit 2; }
            [ "${mode}" != "default" ] ||
                fail "--default-features and --index are mutually exclusive"
            mode="index"
            index_arg="$2"
            shift 2
            ;;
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
        --help|-h)
            usage
            exit 0
            ;;
        -*)
            usage
            fail "unknown option: $1"
            ;;
        *)
            vcpkg_root="$1"
            shift
            ;;
    esac
done

if [ -n "${header_only_arg}${compression_arg}${tls_arg}" ]; then
    [ "${mode}" = "all" ] || fail "--default-features and --index cannot be combined with a feature selection"
    [ -n "${header_only_arg}" ] && [ -n "${compression_arg}" ] && [ -n "${tls_arg}" ] ||
        fail "--header-only, --compression and --tls must be supplied together"
    mode="combo"
fi
if [ "${mode}" = "index" ]; then
    case "${index_arg}" in
        [0-7]) ;;
        *) fail "--index expects 0..7, got: ${index_arg}" ;;
    esac
fi

[ -n "${vcpkg_root}" ] || { usage; echo "usage: scripts/check_vcpkg.sh <vcpkg-root>" >&2; exit 2; }
vcpkg=""
if [ -x "${vcpkg_root}/vcpkg" ]; then
    vcpkg="${vcpkg_root}/vcpkg"
elif [ -x "${vcpkg_root}/vcpkg.exe" ]; then
    vcpkg="${vcpkg_root}/vcpkg.exe"
else
    fail "${vcpkg_root}/vcpkg is not executable; run bootstrap-vcpkg first"
fi
[ -f "${vcpkg_root}/scripts/buildsystems/vcpkg.cmake" ] ||
    fail "${vcpkg_root} is not a vcpkg checkout"
[ -f "${root}/vcpkg/ports/tinyrpc/vcpkg.json" ] || fail "missing vcpkg overlay port"
[ -f "${consumer_src}/CMakeLists.txt" ] || fail "missing consumer project"
[ -f "${consumer_src}/main.cpp" ] || fail "missing consumer source"
[ -f "${header}" ] || fail "missing ${header}"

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
if [ "${mode}" = "combo" ]; then
    combos+=("$(normalize_bool "${header_only_arg}") $(normalize_bool "${compression_arg}") $(normalize_bool "${tls_arg}")")
elif [ "${mode}" = "all" ] || [ "${mode}" = "index" ]; then
    for header_only in False True; do
        for compression in False True; do
            for tls in False True; do
                combos+=("${header_only} ${compression} ${tls}")
            done
        done
    done
fi
if [ "${mode}" = "index" ]; then
    # The list order is the one the CI matrix indexes: header-only outermost, tls
    # innermost, so index 7 is the fully enabled combination. Asking by index keeps one
    # definition of the sequence instead of a second copy of the flags in the workflow.
    combos=("${combos[${index_arg}]}")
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

if [ -n "${VCPKG_TARGET_TRIPLET:-}" ]; then
    triplet="${VCPKG_TARGET_TRIPLET}"
elif is_windows; then
    triplet="x64-windows"
else
    triplet="x64-linux"
fi
jobs="$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 2)"

version="$(tr -d '\r' < "${header}" | sed -n 's/^#define TINYRPC_VERSION_MAJOR \([0-9][0-9]*\)$/\1/p').$(tr -d '\r' < "${header}" | sed -n 's/^#define TINYRPC_VERSION_MINOR \([0-9][0-9]*\)$/\1/p').$(tr -d '\r' < "${header}" | sed -n 's/^#define TINYRPC_VERSION_PATCH \([0-9][0-9]*\)$/\1/p')"
case "${version}" in
    [0-9]*.[0-9]*.[0-9]*) ;;
    *) fail "could not read a version out of ${header}" ;;
esac

work="$(mktemp -d)"
cleanup() { rm -rf "${work}"; }
trap cleanup EXIT

echo "check_vcpkg: vcpkg $("${vcpkg}" version)"
echo "check_vcpkg: version ${version}, triplet ${triplet}"

find_consumer_binary() {
    local build_dir="$1"
    find "${build_dir}" -maxdepth 4 -type f \( -name 'consumer' -o -name 'consumer.exe' \) -print -quit
}

run_consumer() {
    local installed_root="$1"
    local build_dir="$2"
    local header_only="$3"
    local compression="$4"
    local tls="$5"
    local build_native binary output
    build_native="$(native_path "${build_dir}")"
    cmake -S "$(native_path "${consumer_src}")" -B "${build_native}" \
        -DCMAKE_TOOLCHAIN_FILE="$(native_path "${vcpkg_root}/scripts/buildsystems/vcpkg.cmake")" \
        -DVCPKG_INSTALLED_DIR="$(native_path "${installed_root}")" \
        -DVCPKG_TARGET_TRIPLET="${triplet}" \
        -DVCPKG_MANIFEST_MODE=OFF \
        -DCMAKE_BUILD_TYPE=Release \
        -DTINYRPC_EXPECTED_VERSION="${version}" \
        -DTINYRPC_EXPECT_HEADER_ONLY="${header_only}" \
        -DTINYRPC_EXPECT_COMPRESSION="${compression}" \
        -DTINYRPC_EXPECT_TLS="${tls}" >/dev/null
    cmake --build "${build_native}" --config Release -j "${jobs}" >/dev/null
    binary="$(find_consumer_binary "${build_dir}")"
    [ -n "${binary}" ] || fail "consumer binary not found under ${build_dir}"
    output="$("${binary}")"
    echo "check_vcpkg: consumer says: ${output}"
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
    local prefix="$1"
    local name="$2"
    local expected="$3"
    grep -q "^set(tinyrpc_${name}_FOUND ${expected})$" \
        "${prefix}/share/tinyrpc/tinyrpcConfig.cmake" ||
        fail "package config ${name} flag is not ${expected}"
}

assert_archive_present() {
    local prefix="$1"
    local base="$2"
    if [ -f "${prefix}/lib/lib${base}.a" ] || [ -f "${prefix}/lib/${base}.lib" ] ||
        [ -f "${prefix}/lib/lib${base}.lib" ]; then
        return 0
    fi
    fail "missing expected tinyrpc archive for ${base} under ${prefix}/lib"
}

assert_archive_absent() {
    local prefix="$1"
    local base="$2"
    if [ -f "${prefix}/lib/lib${base}.a" ] || [ -f "${prefix}/lib/${base}.lib" ] ||
        [ -f "${prefix}/lib/lib${base}.lib" ]; then
        fail "unexpected tinyrpc archive for ${base} under ${prefix}/lib"
    fi
}

check_package_layout() {
    local prefix="$1"
    local header_only="$2"
    local compression="$3"
    local tls="$4"

    [ -f "${prefix}/include/tinyrpc/tinyrpc.hpp" ] ||
        fail "the vcpkg package does not carry the public umbrella header"
    [ -f "${prefix}/include/tinyrpc/version.hpp" ] ||
        fail "the vcpkg package does not carry tinyrpc headers"
    [ -f "${prefix}/share/tinyrpc/tinyrpcConfig.cmake" ] ||
        fail "tinyrpcConfig.cmake is missing from the vcpkg package"
    [ -f "${prefix}/share/tinyrpc/tinyrpcConfigVersion.cmake" ] ||
        fail "tinyrpcConfigVersion.cmake is missing from the vcpkg package"
    grep -q "PACKAGE_VERSION \"${version}\"" "${prefix}/share/tinyrpc/tinyrpcConfigVersion.cmake" ||
        fail "the vcpkg package reports a version other than ${version}"
    [ -s "${prefix}/share/tinyrpc/copyright" ] ||
        fail "vcpkg_install_copyright produced no share/tinyrpc/copyright"
    grep -q "MIT License" "${prefix}/share/tinyrpc/copyright" ||
        fail "the vcpkg copyright file does not contain LICENSE"
    grep -q "Third-party notices" "${prefix}/share/tinyrpc/copyright" ||
        fail "the vcpkg copyright file does not contain THIRD_PARTY_NOTICES.md"
    grep -q "Apache License" "${prefix}/share/tinyrpc/copyright" ||
        fail "the vcpkg copyright file does not contain complete third-party license texts"
    for file in share/doc/tinyrpc/LICENSE share/doc/tinyrpc/THIRD_PARTY_NOTICES.md; do
        [ -s "${prefix}/${file}" ] || fail "the vcpkg package is missing ${file}"
    done

    if [ "${compression}" = "True" ]; then
        check_config_flag "${prefix}" compression TRUE
        assert_archive_present "${prefix}" tinyrpc_compress
    else
        check_config_flag "${prefix}" compression FALSE
        assert_archive_absent "${prefix}" tinyrpc_compress
    fi
    if [ "${tls}" = "True" ]; then
        check_config_flag "${prefix}" tls TRUE
        check_config_flag "${prefix}" tls_openssl TRUE
        check_config_flag "${prefix}" tls_mbedtls TRUE
        for base in tinyrpc_tls tinyrpc_tls_openssl tinyrpc_tls_mbedtls; do
            assert_archive_present "${prefix}" "${base}"
        done
    else
        check_config_flag "${prefix}" tls FALSE
        check_config_flag "${prefix}" tls_openssl FALSE
        check_config_flag "${prefix}" tls_mbedtls FALSE
        for base in tinyrpc_tls tinyrpc_tls_openssl tinyrpc_tls_mbedtls; do
            assert_archive_absent "${prefix}" "${base}"
        done
    fi

    if [ "${header_only}" = "True" ]; then
        assert_archive_absent "${prefix}" tinyrpc
        [ -f "${prefix}/share/tinyrpc/tinyrpcTargets.cmake" ] ||
            fail "header-only package is missing tinyrpcTargets.cmake"
        grep -q "TINYRPC_HEADER_ONLY=1" "${prefix}/share/tinyrpc/tinyrpcTargets.cmake" ||
            fail "the header-only package target does not export TINYRPC_HEADER_ONLY=1"
    else
        assert_archive_present "${prefix}" tinyrpc
        if grep -q "TINYRPC_HEADER_ONLY=1" "${prefix}/share/tinyrpc/tinyrpcTargets.cmake"; then
            fail "compiled-core package target unexpectedly exports TINYRPC_HEADER_ONLY=1"
        fi
    fi

    if [ "${compression}" = "False" ] && [ "${tls}" = "False" ]; then
        if find "${prefix}" -type f \
            \( -name '*.a' -o -name '*.lib' -o -name '*.so' -o -name '*.so.*' -o -name '*.dylib' -o -name '*.dll' \) \
            -print -quit | grep -q . && [ "${header_only}" = "True" ]; then
            fail "the pure header-only package ships library archives"
        fi
    fi
}

install_manifest_combination() {
    local project="$1"
    local installed_root="$2"
    local header_only="$3"
    local compression="$4"
    local tls="$5"
    local features=""
    mkdir -p "${project}"

    if [ "${header_only}" = "True" ]; then
        features="\"header-only\""
    fi
    if [ "${compression}" = "True" ]; then
        features="${features}${features:+, }\"compression\""
    fi
    if [ "${tls}" = "True" ]; then
        features="${features}${features:+, }\"tls\""
    fi
    if [ -n "${features}" ]; then
        cat > "${project}/vcpkg.json" <<EOF
{
  "name": "tinyrpc-package-check",
  "version-string": "0.0.0",
  "dependencies": [
    {
      "name": "tinyrpc",
      "default-features": false,
      "features": [
        ${features}
      ]
    }
  ]
}
EOF
    else
        cat > "${project}/vcpkg.json" <<'EOF'
{
  "name": "tinyrpc-package-check",
  "version-string": "0.0.0",
  "dependencies": [
    {
      "name": "tinyrpc",
      "default-features": false
    }
  ]
}
EOF
    fi

    echo "check_vcpkg: installing tinyrpc with header-only=${header_only}, compression=${compression}, tls=${tls}"
    (
        cd "${project}"
        "${vcpkg}" install \
            --overlay-ports="$(native_path "${root}/vcpkg/ports")" \
            --triplet "${triplet}" \
            --x-install-root="$(native_path "${installed_root}")"
    )
}

check_default_features() {
    local installed_root="${work}/default-installed"
    local build_dir="${work}/default-consumer-build"
    local empty_dir="${work}/default-empty"
    local prefix moved
    mkdir -p "${empty_dir}"

    echo "check_vcpkg: installing tinyrpc with default features (compression, tls)"
    (
        cd "${empty_dir}"
        "${vcpkg}" install "tinyrpc" \
            --overlay-ports="$(native_path "${root}/vcpkg/ports")" \
            --triplet "${triplet}" \
            --x-install-root="$(native_path "${installed_root}")"
    )
    prefix="${installed_root}/${triplet}"
    check_package_layout "${prefix}" "False" "True" "True"
    [ -f "${prefix}/share/tinyrpc/tinyrpcVendored.cmake" ] ||
        fail "the vcpkg package does not resolve its component dependencies through vcpkg"

    moved="${installed_root}-moved"
    mv "${installed_root}" "${moved}"
    run_consumer "${moved}" "${build_dir}" "False" "True" "True"
    echo "check_vcpkg: default features package installs and consumes"
}

check_combination() {
    local header_only="$1"
    local compression="$2"
    local tls="$3"
    local label="${header_only}-${compression}-${tls}"
    local project="${work}/manifest-${label}"
    local installed_root="${work}/installed-${label}"
    local build_dir="${work}/consumer-${label}"
    local prefix moved

    install_manifest_combination "${project}" "${installed_root}" "${header_only}" "${compression}" "${tls}"
    prefix="${installed_root}/${triplet}"
    check_package_layout "${prefix}" "${header_only}" "${compression}" "${tls}"

    moved="${installed_root}-moved"
    mv "${installed_root}" "${moved}"
    run_consumer "${moved}" "${build_dir}" "${header_only}" "${compression}" "${tls}"
    echo "check_vcpkg: tinyrpc/${version} (header-only=${header_only}, compression=${compression}, tls=${tls}) packages and consumes"
}

if [ "${mode}" = "default" ]; then
    check_default_features
elif [ "${mode}" = "all" ]; then
    check_default_features
fi

for combo in "${combos[@]}"; do
    read -r header_only compression tls <<<"${combo}"
    check_combination "${header_only}" "${compression}" "${tls}"
done

if [ "${mode}" = "combo" ] || [ "${mode}" = "index" ]; then
    echo "check_vcpkg: tinyrpc/${version} checked 1 feature combination"
else
    echo "check_vcpkg: tinyrpc/${version} checked default features and ${#combos[@]} feature combination(s)"
fi