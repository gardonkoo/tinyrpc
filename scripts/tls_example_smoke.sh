#!/usr/bin/env bash
# Runs the shipped examples/ pair against itself -- the one thing that turns the samples from
# "documentation that compiles" into a program CI can fail.
#
# Why this exists: `examples/server.ini` carried a `[tls]` section that no binary ever read,
# which is how a key could go stale while every unit test stayed green. The samples are the
# only readers, so CI has to run them, and run them on the files as shipped. Everything this
# script edits is what a run needs and a checkout cannot carry: an address (the shipped port is
# a documentation value, not a free one) and, for the TLS legs, the four keys that would mean
# committing a private key to the tree. The PEM material is lifted out of
# `tests/tls_fixture.hpp` -- the certificate the tests already use -- rather than added again.
#
# Every leg starts the server from a copy of server.ini, dials it from a copy of client.ini, and
# checks three things: both processes exit 0, the client reports `HTTP/1.1 200`, and the answer
# body is the string the server handler writes. The description the client prints is checked
# too, because "the handshake worked" and "the record layer I configured was used" are
# different claims.
#
# Usage:
#   scripts/tls_example_smoke.sh [--build-dir DIR] [--provider openssl|mbedtls]...
#
# --provider may be repeated; with none given both are run. The plaintext leg runs once: it
# never reaches a provider.

set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${PROJECT_DIR}/build/gcc/release"
PROVIDERS=()

while [ $# -gt 0 ]; do
    case "$1" in
        --build-dir)
            BUILD_DIR="${2:?--build-dir needs a directory}"
            shift 2
            ;;
        --provider)
            PROVIDERS+=("${2:?--provider needs openssl or mbedtls}")
            shift 2
            ;;
        -h | --help)
            sed -n '2,30p' "${BASH_SOURCE[0]}"
            exit 0
            ;;
        *)
            echo "unknown option: $1" >&2
            exit 2
            ;;
    esac
done
if [ "${#PROVIDERS[@]}" -eq 0 ]; then
    PROVIDERS=(openssl mbedtls)
fi

SERVER_BIN="${BUILD_DIR}/examples/tinyrpc_example_tls_server"
CLIENT_BIN="${BUILD_DIR}/examples/tinyrpc_example_tls_client"
for binary in "${SERVER_BIN}" "${CLIENT_BIN}"; do
    if [ ! -x "${binary}" ]; then
        echo "tls example smoke: ${binary} is missing; configure with -DTINYRPC_BUILD_EXAMPLES=ON" >&2
        exit 1
    fi
done

FIXTURE="${PROJECT_DIR}/tests/tls_fixture.hpp"
WORK="$(mktemp -d)"
trap 'rm -rf "${WORK}"' EXIT

# The certificate and key the tests carry, written into the work directory. Two blocks is all
# this needs: the first pair in the fixture is the CN=localhost one every TLS test starts from.
python3 - "${FIXTURE}" "${WORK}" <<'PY'
import re
import sys

text = open(sys.argv[1], encoding="utf-8").read()
blocks = re.findall(r'R"pem\((.*?)\)pem"', text, re.S)
if len(blocks) < 2:
    sys.exit(f"{sys.argv[1]}: expected a certificate and a key, found {len(blocks)} PEM blocks")
certificate, key = blocks[0], blocks[1]
if "BEGIN CERTIFICATE" not in certificate or "PRIVATE KEY" not in key:
    sys.exit(f"{sys.argv[1]}: the first two PEM blocks are not a certificate and a key")
for name, body in (("cert.pem", certificate), ("key.pem", key)):
    with open(f"{sys.argv[2]}/{name}", "w", encoding="utf-8") as handle:
        handle.write(body.rstrip("\n") + "\n")
PY

free_port() {
    python3 - <<'PY'
import socket

sock = socket.socket()
sock.bind(("127.0.0.1", 0))
print(sock.getsockname()[1])
sock.close()
PY
}

fail() {
    local leg="$1"
    shift
    echo "tls example smoke: ${leg}: $*" >&2
    for log in "${WORK}/${leg}".*.out "${WORK}/${leg}".*.err; do
        [ -f "${log}" ] || continue
        echo "--- ${log}" >&2
        cat "${log}" >&2
    done
    exit 1
}

# One server, one client, one answer. The server serves exactly one request and leaves, so the
# client is retried until it connects rather than slept over: a fixed delay either wastes time
# or, on a loaded runner, is not long enough.
run_leg() {
    local leg="$1" server_ini="$2" client_ini="$3" want_desc="$4"
    local client_out="${WORK}/${leg}.client.out"
    local server_out="${WORK}/${leg}.server.out"
    "${SERVER_BIN}" "${server_ini}" >"${server_out}" 2>"${WORK}/${leg}.server.err" &
    local server_pid=$!
    local dialled=0
    for _ in $(seq 1 100); do
        if "${CLIENT_BIN}" "${client_ini}" >"${client_out}" 2>"${WORK}/${leg}.client.err"; then
            dialled=1
            break
        fi
        kill -0 "${server_pid}" 2>/dev/null || break
        sleep 0.1
    done
    local server_status=0
    wait "${server_pid}" || server_status=$?
    [ "${server_status}" -eq 0 ] || fail "${leg}" "the server exited ${server_status}"
    [ "${dialled}" -eq 1 ] || fail "${leg}" "the client never got an answer"
    grep -q "HTTP/1.1 200" "${client_out}" || fail "${leg}" "no HTTP/1.1 200 in the answer"
    grep -q "hello from the tinyrpc \[tls\] sample" "${client_out}" ||
        fail "${leg}" "the answer body is not the one the handler writes"
    grep -qF -- "${want_desc}" "${client_out}" ||
        fail "${leg}" "the client did not run with ${want_desc}"
    grep -q "served 1 request(s), done" "${server_out}" ||
        fail "${leg}" "the server did not report the request it served"
    echo "ok: ${leg}"
}

# A copy of the shipped server file with the address swapped for one nothing holds. `listen` is
# the only key rewritten: everything else is what the reader of the file will see.
copy_server_ini() {
    local target="$1" port="$2"
    sed -E "s|^listen[[:space:]]*=.*|listen = 127.0.0.1:${port}|" \
        "${PROJECT_DIR}/examples/server.ini" >"${target}"
}

copy_client_ini() {
    local target="$1" port="$2"
    sed -E "s|^port[[:space:]]*=.*|port = ${port}|" \
        "${PROJECT_DIR}/examples/client.ini" >"${target}"
}

# The plaintext leg first: it is the one the shipped files describe, and it fails for a reason
# that has nothing to do with certificates.
leg_plaintext() {
    local port
    port="$(free_port)"
    copy_server_ini "${WORK}/plaintext.server.ini" "${port}"
    copy_client_ini "${WORK}/plaintext.client.ini" "${port}"
    run_leg plaintext "${WORK}/plaintext.server.ini" "${WORK}/plaintext.client.ini" "tls=off"
}

# The TLS leg: the same two files with `enabled` flipped, a provider named, and the resolved
# paths to the fixture. On the client side the section is appended whole, because client.ini
# never carried one -- a dial that verifies its peer needs `server_name` as well as
# `trusted_ca`, and #150 refuses the half that is missing instead of handshaking into a
# verification failure.
leg_tls() {
    local provider="$1" port
    port="$(free_port)"
    copy_server_ini "${WORK}/${provider}.server.ini" "${port}"
    sed -i -E "s|^enabled[[:space:]]*=.*|enabled = true|" "${WORK}/${provider}.server.ini"
    printf '\nprovider = %s\ncertificate_chain = %s\nprivate_key = %s\n' \
        "${provider}" "${WORK}/cert.pem" "${WORK}/key.pem" >>"${WORK}/${provider}.server.ini"

    copy_client_ini "${WORK}/${provider}.client.ini" "${port}"
    printf '\n[tls]\nenabled = true\nprovider = %s\nrole = client\nserver_name = localhost\ntrusted_ca = %s\n' \
        "${provider}" "${WORK}/cert.pem" >>"${WORK}/${provider}.client.ini"

    run_leg "${provider}" "${WORK}/${provider}.server.ini" "${WORK}/${provider}.client.ini" \
        "tls=${provider}(client"
}

leg_plaintext
for provider in "${PROVIDERS[@]}"; do
    case "${provider}" in
        openssl | mbedtls) ;;
        *)
            echo "tls example smoke: unknown provider '${provider}'" >&2
            exit 2
            ;;
    esac
    leg_tls "${provider}"
done

echo "tls example smoke: all legs passed"
