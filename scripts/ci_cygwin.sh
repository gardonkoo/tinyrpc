#!/usr/bin/env bash
# Configure, build and test tinyrpc under Cygwin for one I/O backend.
#
# This runs inside bash.exe on the Windows runner. The compiled core archive is
# built here (TINYRPC_HEADER_ONLY=OFF); the header-only delivery mode has its own
# fast Linux gate. The caller restores and saves the ccache directory.
set -euo pipefail

backend="poll"
build_dir="build/cygwin"
header_only="OFF"

while [ "$#" -gt 0 ]; do
    case "$1" in
        --backend)
            backend="$2"
            shift 2
            ;;
        --build-dir)
            build_dir="$2"
            shift 2
            ;;
        --header-only)
            header_only="$2"
            shift 2
            ;;
        *)
            echo "unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

case "${backend}" in
    poll|winpoll|iocp) ;;
    *)
        echo "unsupported Cygwin backend: ${backend} (expected poll, winpoll or iocp)" >&2
        exit 2
        ;;
esac
case "${header_only}" in
    ON|OFF) ;;
    *)
        echo "--header-only must be ON or OFF" >&2
        exit 2
        ;;
esac

jobs="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)"
if [ -z "${jobs}" ] || [ "${jobs}" -lt 1 ] 2>/dev/null; then
    jobs=2
fi

echo "cygwin backend=${backend} build_dir=${build_dir} header_only=${header_only} jobs=${jobs}"

launcher_args=()
if command -v ccache >/dev/null 2>&1; then
    launcher_args=(
        -DCMAKE_C_COMPILER_LAUNCHER=ccache
        -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
    )
fi

cmake -S . -B "${build_dir}" \
    -G "Unix Makefiles" \
    -DCMAKE_MAKE_PROGRAM=/usr/bin/make \
    -DCMAKE_BUILD_TYPE=Release \
    -DTINYRPC_HEADER_ONLY="${header_only}" \
    -DTINYRPC_IO_BACKEND="${backend}" \
    -DTINYRPC_BUILD_TESTS=ON \
    -DTINYRPC_BUILD_IDLC=OFF \
    -DTINYRPC_BUILD_BENCHMARK=OFF \
    -DTINYRPC_BUILD_FUZZ=OFF \
    -DTINYRPC_ENABLE_COMPRESSION=ON \
    -DTINYRPC_ENABLE_TLS=ON \
    "${launcher_args[@]}"

targets=(tinyrpc_tests tinyrpc_platform_tests tinyrpc_windows_smoke tinyrpc_umbrella_consumer)
if [ "${header_only}" = "OFF" ]; then
    targets=(tinyrpc "${targets[@]}")
fi

cmake --build "${build_dir}" --target "${targets[@]}" --parallel "${jobs}"
ctest --test-dir "${build_dir}" --output-on-failure --timeout 300 \
    --parallel "${jobs}" -E "_NOT_BUILT$"

test_binary="$(find "${build_dir}" -type f \( -name 'tinyrpc_tests' -o -name 'tinyrpc_tests.exe' \) -print -quit)"
[ -n "${test_binary}" ] || { echo "cygwin: tinyrpc_tests binary not found under ${build_dir}" >&2; exit 1; }
bash scripts/check_providers.sh "${test_binary}"
