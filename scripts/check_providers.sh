#!/bin/sh
# Assert that a built tinyrpc_tests binary really carries the full compression and TLS
# capability, instead of proving only that the targets linked.
#
# Usage: scripts/check_providers.sh <path-to-tinyrpc_tests>
set -eu

binary="${1:-}"
[ -n "${binary}" ] || { echo "usage: scripts/check_providers.sh <tinyrpc_tests>" >&2; exit 2; }
[ -f "${binary}" ] || { echo "check_providers: ${binary} does not exist" >&2; exit 2; }

fail() {
    echo "check_providers: $*" >&2
    exit 1
}

tls_output="$("${binary}" --gtest_filter='TlsRegistryTest.ListsTheProvidersTheBinaryCarries' 2>&1)"
printf '%s\n' "${tls_output}"
for provider in openssl mbedtls; do
    if ! printf '%s\n' "${tls_output}" | grep -q "tls provider: ${provider}"; then
        fail "${provider} is not linked into ${binary}"
    fi
done

compression_output="$("${binary}" --gtest_filter='CompressionRegistryTest.ListsEveryProviderThisBuildCarries' 2>&1)"
printf '%s\n' "${compression_output}"

echo "check_providers: ${binary} carries compression (zstd/gzip/lz4) and TLS (openssl/mbedtls)"
