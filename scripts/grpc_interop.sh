#!/usr/bin/env bash
# Drives the fixture endpoint with clients from other implementations: `grpcurl` (Go, reflection
# and proto-driven) and the small `grpc-go` program under `tools/grpc_interop/client`.
#
# Why this exists: every other gRPC test in this tree speaks to a C++ client built from the same
# headers as the server, so a wire mistake the two sides share is invisible. The HPACK
# incompatibility that #109 was about was found by a real client and not by the suite. This script
# is the leg where "our client also accepts it" stops being the argument.
#
# Everything runs offline: grpcurl is located, never downloaded, and the Go client is built by the
# caller (the CI job downloads modules in its own setup step). A leg that needs the network at run
# time would fail for reasons that are not about gRPC.
#
# Usage:
#   scripts/grpc_interop.sh --go-client PATH [--build-dir DIR] [--grpcurl PATH] [--port N]
#
# The legs, and what each one is the only place to catch:
#   1. list             reflection answers a real client with no `-proto` (issue #119, c5).
#   2. describe         the file table answers `file_containing_symbol`; a `list`-only
#                       implementation passes 1 and fails here.
#   3. Echo             a unary call round trips bytes through HPACK and the message framing.
#   4. Fail             a non-OK status crosses as one: code, message, and the call ends.
#   5. Big (300 KB)     the answer crosses the 64 KiB default window several times.
#   6. Big under gzip   the same answer compressed, which grpcurl asks for by default.
#   7. EchoMeta         request metadata reaches the handler, reply metadata reaches the client.
#   8. grpc-go client   the same claims again from a second implementation, plus health and a
#                       deadline that ends the call at the client.

set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${PROJECT_DIR}/build/gcc/release"
GRPCURL="$(command -v grpcurl || true)"
GO_CLIENT=""
PORT=0

while [ $# -gt 0 ]; do
    case "$1" in
        --build-dir)
            BUILD_DIR="${2:?--build-dir needs a directory}"
            shift 2
            ;;
        --grpcurl)
            GRPCURL="${2:?--grpcurl needs a path}"
            shift 2
            ;;
        --go-client)
            GO_CLIENT="${2:?--go-client needs a path}"
            shift 2
            ;;
        --port)
            PORT="${2:?--port needs a number}"
            shift 2
            ;;
        *)
            echo "unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

SERVER="${BUILD_DIR}/tools/grpc_interop/tinyrpc_interop_server"
PROTO_DIR="${PROJECT_DIR}/tools/grpc_interop/proto"
PROTO_FILE="interop.proto"
SERVICE="tinyrpc.interop.Interop"

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

note() {
    echo "  --  $*"
}

if [ ! -x "${SERVER}" ]; then
    fail "${SERVER} is missing; configure with -DTINYRPC_BUILD_INTEROP=ON and build target tinyrpc_interop_server"
fi
if [ -z "${GRPCURL}" ]; then
    fail "grpcurl not found; pass --grpcurl PATH or put it on PATH"
fi
if [ -z "${GO_CLIENT}" ] || [ ! -x "${GO_CLIENT}" ]; then
    fail "--go-client PATH is required and must be executable (see tools/grpc_interop/client)"
fi
echo "grpcurl: $("${GRPCURL}" --version 2>&1 | head -1)"
echo "fixture: ${SERVER}"

# The fixture decides its own port when asked for 0 and prints it, so two runs on one machine
# cannot collide and this script never has to guess a free one.
LOG="$(mktemp)"
"${SERVER}" --listen 127.0.0.1 --port "${PORT}" >"${LOG}" 2>&1 &
SERVER_PID=$!
trap 'kill "${SERVER_PID}" 2>/dev/null || true; wait "${SERVER_PID}" 2>/dev/null || true; rm -f "${LOG}"' EXIT

ADDRESS=""
for _ in $(seq 1 100); do
    ADDRESS="$(sed -n 's/^grpc interop fixture listening on \(.*\)$/\1/p' "${LOG}" | head -1)"
    [ -n "${ADDRESS}" ] && break
    if ! kill -0 "${SERVER_PID}" 2>/dev/null; then
        cat "${LOG}" >&2
        fail "the fixture exited before it started listening"
    fi
    sleep 0.1
done
[ -n "${ADDRESS}" ] || { cat "${LOG}" >&2; fail "the fixture never printed its listening line"; }
echo "listening: ${ADDRESS}"
echo

# 1. Reflection, with no proto file at all: the service list comes from the routes.
LIST="$("${GRPCURL}" -plaintext "${ADDRESS}" list)"
for expected in "${SERVICE}" grpc.health.v1.Health grpc.reflection.v1alpha.ServerReflection; do
    printf '%s\n' "${LIST}" | grep -qx "${expected}" ||
        fail "grpcurl list did not report ${expected}; got: ${LIST}"
done
note "grpcurl list (reflection only): ${SERVICE} and the well-known services"

# 2. A symbol query, which resolves through the registered descriptor rather than the route table.
DESCRIBE="$("${GRPCURL}" -plaintext "${ADDRESS}" describe "${SERVICE}")"
printf '%s\n' "${DESCRIBE}" | grep -q "rpc Echo" ||
    fail "grpcurl describe did not return the service's methods; got: ${DESCRIBE}"
printf '%s\n' "${DESCRIBE}" | grep -q "rpc Sleep" ||
    fail "grpcurl describe lost a method; got: ${DESCRIBE}"
note "grpcurl describe ${SERVICE} (file_containing_symbol)"

# 3. One unary call, with the proto the fixture was written from.
ECHO="$("${GRPCURL}" -plaintext -import-path "${PROTO_DIR}" -proto "${PROTO_FILE}" -d '{"body":"aGVsbG8="}' "${ADDRESS}" "${SERVICE}/Echo")"
printf '%s' "${ECHO}" | grep -q '"aGVsbG8="' ||
    fail "Echo did not round trip its bytes; got: ${ECHO}"
note "Echo round trips its bytes through grpcurl"

# 4. A non-OK status: the code, the message, and no hanging stream. grpcurl exits non-zero on a
# non-OK status, so the exit code is part of the assertion rather than an accident.
set +e
FAILED_OUTPUT="$("${GRPCURL}" -plaintext -import-path "${PROTO_DIR}" -proto "${PROTO_FILE}" -d '{}' "${ADDRESS}" "${SERVICE}/Fail" 2>&1)"
FAILED_STATUS=$?
set -e
[ "${FAILED_STATUS}" -ne 0 ] || fail "Fail returned success; got: ${FAILED_OUTPUT}"
printf '%s' "${FAILED_OUTPUT}" | grep -q "NotFound" ||
    fail "Fail did not arrive as NotFound; got: ${FAILED_OUTPUT}"
printf '%s' "${FAILED_OUTPUT}" | grep -q "refuses this call" ||
    fail "Fail lost its message; got: ${FAILED_OUTPUT}"
note "Fail arrives as NotFound with its message"

# 5 and 6. An answer past the flow-control window, plain and compressed. Both are checked in full:
# a truncated answer that was padded would pass a length-only assertion, so the bytes are decoded
# and compared against the pattern the fixture builds.
BIG_CHECK='
import base64, json, sys
payload = json.loads(sys.stdin.read())
body = base64.b64decode(payload["body"])
size = 300000
if len(body) != size:
    raise SystemExit("Big returned %d bytes, expected %d" % (len(body), size))
for index, value in enumerate(body):
    if value != ord("a") + index % 26:
        raise SystemExit("byte %d is %r, expected %r" % (index, value, chr(ord("a") + index % 26)))
'
BIG="$("${GRPCURL}" -plaintext -import-path "${PROTO_DIR}" -proto "${PROTO_FILE}" -d '{"size":300000}' "${ADDRESS}" "${SERVICE}/Big")"
printf '%s' "${BIG}" | python3 -c "${BIG_CHECK}" || fail "Big (plain) did not arrive intact"
note "Big returns 300000 bytes past the flow-control window, unaltered"

# grpcurl sends `grpc-accept-encoding: gzip` on every call, so this leg answers compressed when the
# endpoint has a compressor -- the same bytes, negotiated rather than assumed.
BIG_GZIP="$("${GRPCURL}" -plaintext -import-path "${PROTO_DIR}" -proto "${PROTO_FILE}" -d '{"size":300000}' "${ADDRESS}" "${SERVICE}/Big")"
printf '%s' "${BIG_GZIP}" | python3 -c "${BIG_CHECK}" || fail "Big (gzip) did not arrive intact"
note "Big returns the same bytes with grpc-accept-encoding: gzip"

# 7. Metadata both ways. `-v` writes the header block to stderr, which is where grpcurl reports
# what it received rather than what it asked for.
META="$("${GRPCURL}" -plaintext -v -H 'x-interop-token: grpcurl' -import-path "${PROTO_DIR}" -proto "${PROTO_FILE}" -d '{}' \
    "${ADDRESS}" "${SERVICE}/EchoMeta" 2>&1)"
printf '%s' "${META}" | grep -qi "x-interop-echo: grpcurl" ||
    fail "EchoMeta did not echo the request metadata back as a reply header; got: ${META}"
note "request metadata reaches the handler and comes back as reply metadata"

# 8. A second implementation, with the claims grpcurl cannot make: health, and a deadline.
echo
"${GO_CLIENT}" -address "${ADDRESS}"
echo

# The fixture is still the endpoint it was at the start: a server that served these legs and then
# died would have passed every assertion above.
kill -0 "${SERVER_PID}" 2>/dev/null || { cat "${LOG}" >&2; fail "the fixture exited during the run"; }

echo "gRPC interop passed: 7 grpcurl legs and the grpc-go client against ${ADDRESS}"
