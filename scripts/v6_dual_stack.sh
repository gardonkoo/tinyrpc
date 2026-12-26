#!/usr/bin/env bash
# Serve one v4 leg and one v6 leg with the shipped examples, then dial each from a client that
# could not have reached the other: the two addresses differ by family, not by port.
#
# Why this exists: `scripts/v6_gate.sh` proves the suite does not skip on a host that has `::1`,
# and that is the honest ceiling of a loopback. It cannot show that a listener opened on a v6
# wildcard accepts a connection that arrived over a v6 interface, because on a loopback the
# kernel answers for both families from the same place. This script moves the server and the
# client apart -- two containers on a dual-stack bridge network, or two processes on two
# loopbacks -- so the answer is evidence that the family was carried end to end.
#
# The library keeps one listener per family (`IPV6_V6ONLY=SERVE_ONE_FAMILY`), so a dual-stack
# deployment is two listeners, and this script runs it that way: a v4 leg on `0.0.0.0` and a v6
# leg on `::`, two clients, two answers. A single listener answering both would be a different
# design and this script would not be able to tell it from a `::` listener that quietly bound
# the v4 wildcard instead.
#
# Usage:
#   scripts/v6_dual_stack.sh --mode loopback --build-dir <build-tree>
#   scripts/v6_dual_stack.sh --mode docker   --build-dir <build-tree> [--image <tag>]
#
# `loopback` needs nothing but the two example binaries: it is what macOS and Windows carry,
# where there is no docker daemon to borrow. `docker` builds `scripts/v6_dual_stack.Dockerfile`
# into a local image, creates one bridge network carrying a v4 and a v6 subnet, and puts the
# server in one container and the client in another. Nothing here is skipped: a host without a
# v6 loopback fails the v4 leg too, because a dual-stack claim that silently degrades to v4 is
# the failure this script exists to catch.
set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${PROJECT_DIR}"

MODE=""
BUILD_DIR=""
IMAGE="tinyrpc-v6-dual-stack:local"
NETWORK="tinyrpc-v6-dual-stack"
SUBNET4="172.30.0.0/24"
SUBNET6="fd00:c0de::/64"
IP4="172.30.0.2"
IP6="fd00:c0de::2"
PORT="9000"
BODY="hello from the tinyrpc [tls] sample"

usage() {
    sed -n '2,30p' "${BASH_SOURCE[0]}" >&2
    exit 2
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --mode) MODE="${2:?--mode needs loopback or docker}"; shift 2 ;;
        --build-dir) BUILD_DIR="${2:?--build-dir needs a directory}"; shift 2 ;;
        --image) IMAGE="${2:?--image needs a tag}"; shift 2 ;;
        -h | --help) usage ;;
        *) echo "v6 dual stack: unknown argument: $1" >&2; usage ;;
    esac
done
case "${MODE}" in
    loopback | docker) ;;
    *) echo "v6 dual stack: --mode must be loopback or docker" >&2; usage ;;
esac
[ -n "${BUILD_DIR}" ] || usage

PYTHON=""
for candidate in python3 python; do
    if command -v "${candidate}" >/dev/null 2>&1; then
        PYTHON="${candidate}"
        break
    fi
done
[ -n "${PYTHON}" ] || { echo "v6 dual stack: no python to probe ports with" >&2; exit 2; }

find_binary() {
    local name="$1"
    local found
    found="$(find "${BUILD_DIR}" -type f -name "${name}*" -perm -u+x -print -quit 2>/dev/null || true)"
    [ -n "${found}" ] || found="$(find "${BUILD_DIR}" -type f -name "${name}*" -print -quit 2>/dev/null || true)"
    [ -n "${found}" ] || {
        echo "v6 dual stack: ${name} not found under ${BUILD_DIR}; configure with -DTINYRPC_BUILD_EXAMPLES=ON" >&2
        exit 1
    }
    printf '%s\n' "${found}"
}

SERVER_BIN="$(find_binary tinyrpc_example_tls_server)"
CLIENT_BIN="$(find_binary tinyrpc_example_tls_client)"

fail() {
    local leg="$1"
    shift
    echo "v6 dual stack: ${leg}: $*" >&2
    local log
    for log in "${WORK}"/"${leg}".*; do
        [ -f "${log}" ] || continue
        echo "--- ${log}" >&2
        cat "${log}" >&2
    done
    exit 1
}

# The probe goes around the library: the question is whether this host could carry the family
# at all, and a Python socket answers that without depending on the code under test.
can_bind() {
    "${PYTHON}" - "$1" <<'PY'
import socket
import sys

family = socket.AF_INET6 if sys.argv[1] == "v6" else socket.AF_INET
address = "::1" if family == socket.AF_INET6 else "127.0.0.1"
probe = socket.socket(family, socket.SOCK_STREAM)
try:
    probe.bind((address, 0))
except OSError:
    raise SystemExit(1)
finally:
    probe.close()
PY
}

free_port() {
    "${PYTHON}" - "$1" <<'PY'
import socket
import sys

family = socket.AF_INET6 if sys.argv[1] == "v6" else socket.AF_INET
address = "::1" if family == socket.AF_INET6 else "127.0.0.1"
probe = socket.socket(family, socket.SOCK_STREAM)
probe.bind((address, 0))
print(probe.getsockname()[1])
probe.close()
PY
}

# A copy of the shipped file with only the address swapped: everything else is what a reader of
# the file sees, and a leg that rewrote more of it would be testing a file nobody ships.
copy_server_ini() {
    local target="$1" host="$2" port="$3"
    sed -E "s|^listen[[:space:]]*=.*|listen = ${host}:${port}|" \
        "${PROJECT_DIR}/examples/server.ini" >"${target}"
}

copy_client_ini() {
    local target="$1" host="$2" port="$3"
    sed -E \
        -e "s|^host[[:space:]]*=.*|host = ${host}|" \
        -e "s|^port[[:space:]]*=.*|port = ${port}|" \
        "${PROJECT_DIR}/examples/client.ini" >"${target}"
}

# Both legs answer the same way, whichever side of the socket they came from.
assert_leg() {
    local leg="$1" server_log="$2" client_out="$3"
    grep -q "HTTP/1.1 200" "${client_out}" || fail "${leg}" "no HTTP/1.1 200 in the answer"
    grep -qF -- "${BODY}" "${client_out}" || fail "${leg}" "the answer body is not the one the handler writes"
    grep -q "served 1 request(s), done" "${server_log}" || fail "${leg}" "the server did not report the request it served"
}

# One server, one client, one answer. The listener announces itself on stdout before it serves,
# and that line is the readiness signal: the client is started once, against a listener that has
# already printed it. Retrying the client instead would let a half-opened attempt consume the one
# request this sample serves, and the run would then judge a retry that had nothing left to reach.
run_loopback_leg() {
    local leg="$1" listen_host="$2" dial_host="$3" family="$4"
    local port server_ini client_ini
    port="$(free_port "${family}")"
    server_ini="${WORK}/${leg}.server.ini"
    client_ini="${WORK}/${leg}.client.ini"
    copy_server_ini "${server_ini}" "${listen_host}" "${port}"
    copy_client_ini "${client_ini}" "${dial_host}" "${port}"

    "${SERVER_BIN}" "${server_ini}" >"${WORK}/${leg}.server.out" 2>"${WORK}/${leg}.server.err" &
    local server_pid=$!
    local ready=0
    for _ in $(seq 1 200); do
        if grep -q "serving one request" "${WORK}/${leg}.server.out" 2>/dev/null; then
            ready=1
            break
        fi
        kill -0 "${server_pid}" 2>/dev/null || break
        sleep 0.05
    done
    if [ "${ready}" -eq 0 ]; then
        wait "${server_pid}" || true
        fail "${leg}" "the listener never announced itself on ${listen_host}"
    fi

    local client_status=0
    "${CLIENT_BIN}" "${client_ini}" >"${WORK}/${leg}.client.out" 2>"${WORK}/${leg}.client.err" ||
        client_status=$?
    local server_status=0
    wait "${server_pid}" || server_status=$?
    [ "${server_status}" -eq 0 ] || fail "${leg}" "the server exited ${server_status}"
    if [ "${client_status}" -ne 0 ]; then
        fail "${leg}" "the client exited ${client_status} against a listener that was up"
    fi
    if [ ! -s "${WORK}/${leg}.client.out" ]; then
        fail "${leg}" "the client exited 0 without printing an answer"
    fi
    assert_leg "${leg}" "${WORK}/${leg}.server.out" "${WORK}/${leg}.client.out"
    echo "ok: ${leg} (${listen_host} <- ${dial_host})"
}

run_docker_leg() {
    local leg="$1" ip_flag="$2" ip_value="$3" listen_host="$4" dial_host="$5" port="$6"
    local server_ini client_ini container="${NETWORK}-${leg}"
    server_ini="build/v6-dual-stack/${leg}.server.ini"
    client_ini="build/v6-dual-stack/${leg}.client.ini"
    copy_server_ini "${PROJECT_DIR}/${server_ini}" "${listen_host}" "${port}"
    copy_client_ini "${PROJECT_DIR}/${client_ini}" "${dial_host}" "${port}"

    docker run -d --name "${container}" --network "${NETWORK}" "${ip_flag}" "${ip_value}" \
        -v "${PROJECT_DIR}:/src" -w /src "${IMAGE}" \
        "/src/${SERVER_BIN#./}" "/src/${server_ini}" >/dev/null

    local dialled=0
    for _ in $(seq 1 60); do
        if docker run --rm --network "${NETWORK}" -v "${PROJECT_DIR}:/src" -w /src "${IMAGE}" \
            "/src/${CLIENT_BIN#./}" "/src/${client_ini}" \
            >"${WORK}/${leg}.client.out" 2>"${WORK}/${leg}.client.err"; then
            dialled=1
            break
        fi
        sleep 0.5
    done

    docker logs "${container}" >"${WORK}/${leg}.server.out" 2>"${WORK}/${leg}.server.err" || true
    local server_status=0
    docker wait "${container}" >/dev/null 2>&1 || server_status=$?
    docker rm -f "${container}" >/dev/null 2>&1 || true

    [ "${dialled}" -eq 1 ] || fail "${leg}" "the client never got an answer over ${dial_host}"
    assert_leg "${leg}" "${WORK}/${leg}.server.out" "${WORK}/${leg}.client.out"
    echo "ok: ${leg} (${listen_host} <- ${dial_host})"
}

if [ "${MODE}" = "loopback" ]; then
    WORK="$(mktemp -d)"
    trap 'rm -rf "${WORK}"' EXIT
fi

# The host has to be able to carry both families before either leg means anything: a machine
# with v6 compiled out would otherwise report the v4 leg green and the claim would be one
# family wide.
can_bind v4 || { echo "v6 dual stack: this host cannot bind 127.0.0.1" >&2; exit 1; }
can_bind v6 || { echo "v6 dual stack: this host cannot bind ::1, so there is no dual stack to prove" >&2; exit 1; }

if [ "${MODE}" = "loopback" ]; then
    run_loopback_leg v4 0.0.0.0 127.0.0.1 v4
    run_loopback_leg v6 :: ::1 v6
else
    WORK="$(mktemp -d)"
    trap 'rm -rf "${WORK}"; docker rm -f "${NETWORK}-v4" "${NETWORK}-v6" >/dev/null 2>&1 || true; docker network rm "${NETWORK}" >/dev/null 2>&1 || true' EXIT
    mkdir -p build/v6-dual-stack

    docker build -f scripts/v6_dual_stack.Dockerfile -t "${IMAGE}" . >/dev/null
    docker network rm "${NETWORK}" >/dev/null 2>&1 || true
    # One network, both subnets: the two containers share a link and each is reachable on the
    # address of its own family. A v6-only network would prove v6 and say nothing about the
    # v4 leg, and the claim under test is dual stack.
    docker network create --driver bridge --ipv6 \
        --subnet "${SUBNET4}" --subnet "${SUBNET6}" "${NETWORK}" >/dev/null

    run_docker_leg v4 --ip "${IP4}" 0.0.0.0 "${IP4}" "${PORT}"
    run_docker_leg v6 --ip6 "${IP6}" :: "${IP6}" "${PORT}"
fi

echo "v6 dual stack: both families answered"
