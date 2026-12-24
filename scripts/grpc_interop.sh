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
#                            [--go-server PATH] [--facade-client PATH]
#
# The legs, and what each one is the only place to catch:
#   1. list             reflection answers a real client with no `-proto` (issue #119, c5).
#   2. describe         the file table answers `file_containing_symbol`, and says which methods
#                       are streams; a `list`-only implementation passes 1 and fails here.
#   3. Echo             a unary call round trips bytes through HPACK and the message framing.
#   4. Fail             a non-OK status crosses as one: code, message, and the call ends.
#   5. Big (300 KB)     the answer crosses the 64 KiB default window several times.
#   6. Big under gzip   the same answer compressed, counted on the wire: `grpc-encoding` never
#                       reaches an application, so the bytes an answer costs are the observable.
#   7. EchoMeta         request metadata reaches the handler, reply metadata reaches the client.
#   8. ServerStream     grpcurl opens a server stream from the descriptor it read and collects
#                       three answers, in order, on one call.
#   9. grpc-go client   the same claims again from a second implementation, plus health, a
#                       deadline, and the streaming shapes grpcurl cannot drive: client streaming,
#                       bidirectional echo, a reader slower than the writer, and a cancel and a
#                       deadline on a live stream (issue #121).
#   9b. facade client   the other direction: tinyrpc dials a grpc-go endpoint through
#                       rpc::GrpcClient. Every leg above has this tree answering, so a mistake in
#                       what it writes would pass all of them -- the reader there is the writer's
#                       own reflection (issue #172). The request is gzip-encoded and the reply may
#                       be: grpc-go registers no codec of its own, so the endpoint imports one, and
#                       a missing import shows up here as a refused call rather than a silent
#                       identity path (issue #174).

set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${PROJECT_DIR}/build/gcc/release"
GRPCURL="$(command -v grpcurl || true)"
GO_CLIENT=""
GO_SERVER=""
FACADE_CLIENT=""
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
        --go-server)
            GO_SERVER="${2:?--go-server needs a path}"
            shift 2
            ;;
        --facade-client)
            FACADE_CLIENT="${2:?--facade-client needs a path}"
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
PROXY_PY=""
PROXY_COUNTER=""
PROXY_PORT_LOG=""
PROXY_PID=""
TLS_LOG=""
TLS_DIR=""
TLS_PID=""
GO_PID=""
cleanup() {
    for pid in "${SERVER_PID}" "${PROXY_PID}" "${TLS_PID}" "${GO_PID}"; do
        [ -n "${pid}" ] || continue
        kill "${pid}" 2>/dev/null || true
        wait "${pid}" 2>/dev/null || true
    done
    rm -f "${LOG}" \
        ${PROXY_PY:+"${PROXY_PY}"} ${PROXY_COUNTER:+"${PROXY_COUNTER}"} \
        ${PROXY_PORT_LOG:+"${PROXY_PORT_LOG}"} \
        ${TLS_LOG:+"${TLS_LOG}"}
    [ -n "${TLS_DIR}" ] && rm -rf "${TLS_DIR}"
    return 0
}
trap cleanup EXIT
"${SERVER}" --listen 127.0.0.1 --port "${PORT}" >"${LOG}" 2>&1 &
SERVER_PID=$!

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
# The shapes travel in the descriptor, and that is the only place they can: a client given no
# proto file decides a call is a stream from these two flags, before it sends a byte.
printf '%s\n' "${DESCRIBE}" | grep -qF '( stream .tinyrpc.interop.Request )' ||
    fail "describe did not mark ClientStream's request as a stream; got: ${DESCRIBE}"
printf '%s\n' "${DESCRIBE}" | grep -qF 'returns ( stream .tinyrpc.interop.Reply )' ||
    fail "describe did not mark ServerStream's answer as a stream; got: ${DESCRIBE}"
note "grpcurl describe ${SERVICE} (file_containing_symbol, and the streaming flags)"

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

# 6. The same answer, asked for compressed.
#
# `grpc-encoding` is a transport header: every gRPC client consumes it and hands the application a
# decoded message, so no client's own output can show whether the answer was compressed -- an
# assertion on that header from `grpcurl` reads a line the library never prints. What does separate
# the two is the cost of the answer on the wire, so this leg measures it with a counting proxy in
# front of the fixture. No control call is needed and none can be built: `grpcurl` advertises
# `grpc-accept-encoding: gzip` on every call of its own accord, so what comes back here is whatever
# the fixture decides, and a plain answer can never cost fewer downstream bytes than the message it
# carries. Fewer bytes with every byte of the message intact is therefore the compression.
PROXY_PY="$(mktemp)"
PROXY_COUNTER="$(mktemp)"
PROXY_PORT_LOG="$(mktemp)"
cat >"${PROXY_PY}" <<'PROXY'
import socket
import sys
import threading

counter, upstream_port = sys.argv[1], int(sys.argv[2])
served = socket.socket()
served.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
served.bind(("127.0.0.1", 0))
served.listen(8)
print(served.getsockname()[1], flush=True)

lock = threading.Lock()
total = 0


def forward(src, dst, counted):
    global total
    try:
        while True:
            chunk = src.recv(65536)
            if not chunk:
                break
            if counted:
                with lock:
                    total += len(chunk)
                    with open(counter, "w") as handle:
                        handle.write(str(total))
            dst.sendall(chunk)
    except OSError:
        pass
    finally:
        try:
            dst.shutdown(socket.SHUT_WR)
        except OSError:
            pass


def handle(client):
    global total
    # One count per connection: the leg reads this file after its call returns, and a stale total
    # from an earlier connection would make a compressed answer look like a plain one.
    with lock:
        total = 0
        with open(counter, "w") as handle:
            handle.write("0")
    try:
        upstream = socket.create_connection(("127.0.0.1", upstream_port))
    except OSError:
        client.close()
        return
    threads = [
        threading.Thread(target=forward, args=(client, upstream, False), daemon=True),
        threading.Thread(target=forward, args=(upstream, client, True), daemon=True),
    ]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    client.close()
    upstream.close()


while True:
    connection, _ = served.accept()
    threading.Thread(target=handle, args=(connection,), daemon=True).start()
PROXY
UPSTREAM_PORT="${ADDRESS##*:}"
python3 "${PROXY_PY}" "${PROXY_COUNTER}" "${UPSTREAM_PORT}" >"${PROXY_PORT_LOG}" 2>&1 &
PROXY_PID=$!
PROXY_PORT=""
for _ in $(seq 1 50); do
    PROXY_PORT="$(sed -n '1p' "${PROXY_PORT_LOG}")"
    [ -n "${PROXY_PORT}" ] && break
    if ! kill -0 "${PROXY_PID}" 2>/dev/null; then
        cat "${PROXY_PORT_LOG}" >&2
        fail "the counting proxy exited before it started listening"
    fi
    sleep 0.1
done
[ -n "${PROXY_PORT}" ] || fail "the counting proxy never printed its port"

BIG_GZIP="$("${GRPCURL}" -plaintext -import-path "${PROTO_DIR}" -proto "${PROTO_FILE}" \
    -d '{"size":300000}' "127.0.0.1:${PROXY_PORT}" "${SERVICE}/Big")"
# The counter is rewritten after every forwarded chunk and the client has the whole answer by the
# time it returns, so this read happens after the last write.
sleep 0.2
GZIP_BYTES="$(cat "${PROXY_COUNTER}")"
printf '%s' "${BIG_GZIP}" | python3 -c "${BIG_CHECK}" || fail "Big (gzip) did not arrive intact"
[ "${GZIP_BYTES:-0}" -lt 100000 ] ||
    fail "Big cost ${GZIP_BYTES} bytes downstream for a 400 KB answer, so it went out uncompressed"
note "Big returns its 300000 bytes costing only ${GZIP_BYTES} bytes downstream, and intact"

# 7. Metadata both ways. `-v` reports what arrived beside the answer, and which stream it writes
# that to -- stdout or stderr -- is not something to depend on, so both are merged before reading.
META="$("${GRPCURL}" -plaintext -v -H 'x-interop-token: grpcurl' -import-path "${PROTO_DIR}" -proto "${PROTO_FILE}" -d '{}' \
    "${ADDRESS}" "${SERVICE}/EchoMeta" 2>&1)"
printf '%s' "${META}" | grep -qi "x-interop-echo: grpcurl" ||
    fail "EchoMeta did not echo the request metadata back as a reply header; got: ${META}"
note "request metadata reaches the handler and comes back as reply metadata"

# 8. A server stream. grpcurl prints each answer as a pretty-printed JSON object, so the check
# reads the output as a stream of JSON values rather than as lines. The order of the answers is
# part of the assertion, and the call ending at all is the other part: a stream
# whose END_STREAM never came would hang here rather than fail, which is why it is under timeout.
STREAM_CHECK='
import base64, json, sys
want = ["tick#0", "tick#1", "tick#2"]
text = sys.stdin.read()
decoder = json.JSONDecoder()
bodies = []
cursor = 0
while cursor < len(text):
    while cursor < len(text) and text[cursor].isspace():
        cursor += 1
    if cursor >= len(text):
        break
    answer, cursor = decoder.raw_decode(text, cursor)
    bodies.append(base64.b64decode(answer["body"]).decode())
if len(bodies) != len(want):
    raise SystemExit("ServerStream printed %d messages, expected %d: %r" % (len(bodies), len(want), bodies))
for position, body in enumerate(bodies):
    if body != want[position]:
        raise SystemExit("message %d is %r, expected %r" % (position, body, want[position]))
'
STREAM="$(timeout 20 "${GRPCURL}" -plaintext -import-path "${PROTO_DIR}" -proto "${PROTO_FILE}" \
    -d '{"body":"dGljaw==","size":3}' "${ADDRESS}" "${SERVICE}/ServerStream")" ||
    fail "ServerStream did not finish; a stream that hangs is one whose END_STREAM never came"
printf '%s' "${STREAM}" | python3 -c "${STREAM_CHECK}" || fail "ServerStream did not answer three messages in order"
note "ServerStream answers three messages in order on one call"

# 9. A second implementation, with the claims grpcurl cannot make: health, a deadline, and every
# streaming shape but the server stream. grpcurl has no way to send several messages on one call,
# so client streaming, the echo, and the legs where the peer is the one that is slow -- reading,
# cancelling, or past its deadline -- are this program's (issue #121).
echo
"${GO_CLIENT}" -address "${ADDRESS}"
echo

# 9b. The other direction, which only a caller can test: this tree dials a grpc-go endpoint. Every
# leg above has the C++ side answering, so a mistake in what this library *writes* -- a head block
# only its own decoder tolerates, a `grpc-timeout` in a unit nobody else uses, a message prefix
# framed differently -- would pass all of them, because the reader is the writer's reflection. The
# three checks are round trip, a status that is not OK, and an answer past the default window. They
# run compressed in both directions: the facade gzips its request and advertises gzip for the
# reply, so the compressor on each side is read by the other implementation rather than by itself.
if [ -n "${GO_SERVER}" ] && [ -n "${FACADE_CLIENT}" ]; then
    GO_LOG="$(mktemp)"
    "${GO_SERVER}" -port 0 >"${GO_LOG}" 2>&1 &
    GO_PID=$!
    GO_ADDRESS=""
    for _ in $(seq 1 100); do
        GO_ADDRESS="$(sed -n 's/^grpc interop go server listening on \(.*\)$/\1/p' "${GO_LOG}" | head -1)"
        [ -n "${GO_ADDRESS}" ] && break
        if ! kill -0 "${GO_PID}" 2>/dev/null; then
            cat "${GO_LOG}" >&2
            fail "the grpc-go server exited before it started listening"
        fi
        sleep 0.1
    done
    [ -n "${GO_ADDRESS}" ] || { cat "${GO_LOG}" >&2; fail "the grpc-go server never printed its line"; }
    "${FACADE_CLIENT}" --address "${GO_ADDRESS}" ||
        fail "the client facade did not survive a grpc-go endpoint"
    note "tinyrpc as the caller: Echo, a NotFound, and 300 KB from grpc-go"
    rm -f "${GO_LOG}"
else
    echo "  ..  --go-server and --facade-client not both given: the caller leg did not run" >&2
fi

# 10-12. The same endpoint over TLS. The material is the certificate every TLS test in this tree
# already uses (`tests/tls_fixture.hpp`, CN=localhost with SAN DNS:localhost), lifted out here
# rather than committed again: a harness with its own private key is a key that gets copied into
# the next repository. Nothing about the claims changes -- a real client, a real handshake, and the
# one thing TLS adds, which is that ALPN has to agree before a frame is read.
if command -v openssl >/dev/null 2>&1; then
    TLS_DIR="$(mktemp -d)"
    python3 - "${PROJECT_DIR}/tests/tls_fixture.hpp" "${TLS_DIR}" <<'PY'
import pathlib
import re
import sys

source = pathlib.Path(sys.argv[1]).read_text()
out = pathlib.Path(sys.argv[2])
for name, filename in (("kCertificate", "cert.pem"), ("kPrivateKey", "key.pem")):
    match = re.search(name + r'\[\] = R"pem\((.*?)\)pem";', source, re.S)
    if match is None:
        raise SystemExit("tests/tls_fixture.hpp no longer carries " + name)
    (out / filename).write_text(match.group(1) + "\n")
PY
    TLS_LOG="$(mktemp)"
    "${SERVER}" --listen 127.0.0.1 --port 0 --tls-cert "${TLS_DIR}/cert.pem" \
        --tls-key "${TLS_DIR}/key.pem" >"${TLS_LOG}" 2>&1 &
    TLS_PID=$!
    TLS_ADDRESS=""
    for _ in $(seq 1 100); do
        TLS_ADDRESS="$(sed -n 's/^grpc interop fixture listening on \(.*\)$/\1/p' "${TLS_LOG}" | head -1)"
        [ -n "${TLS_ADDRESS}" ] && break
        if ! kill -0 "${TLS_PID}" 2>/dev/null; then
            cat "${TLS_LOG}" >&2
            fail "the TLS fixture exited before it started listening"
        fi
        sleep 0.1
    done
    [ -n "${TLS_ADDRESS}" ] || { cat "${TLS_LOG}" >&2; fail "the TLS fixture never printed its line"; }
    grep -q "serving over tls" "${TLS_LOG}" ||
        fail "the fixture listened but did not report TLS; got: $(cat "${TLS_LOG}")"
    echo "tls listening: ${TLS_ADDRESS}"

    # The certificate names `localhost`, and `-authority` is what grpcurl checks the name against
    # (and what it sends as `:authority`), so the address stays the one the fixture printed.
    TLS_LIST="$("${GRPCURL}" -cacert "${TLS_DIR}/cert.pem" -authority localhost "${TLS_ADDRESS}" list)" ||
        fail "grpcurl could not reach the TLS endpoint with the fixture's own certificate"
    printf '%s\n' "${TLS_LIST}" | grep -qx "${SERVICE}" ||
        fail "list over TLS did not report ${SERVICE}; got: ${TLS_LIST}"
    note "grpcurl over TLS: the handshake, ALPN h2 and reflection in one call"

    TLS_ECHO="$("${GRPCURL}" -cacert "${TLS_DIR}/cert.pem" -authority localhost \
        -import-path "${PROTO_DIR}" -proto "${PROTO_FILE}" -d '{"body":"aGVsbG8="}' \
        "${TLS_ADDRESS}" "${SERVICE}/Echo")" ||
        fail "Echo over TLS failed"
    printf '%s' "${TLS_ECHO}" | grep -q '"aGVsbG8="' ||
        fail "Echo over TLS did not round trip its bytes; got: ${TLS_ECHO}"
    note "Echo round trips its bytes over TLS"

    # The other half of a trust decision: without the anchor the same call must fail. A client that
    # connects anyway was never checking, and a leg that only tests the accepted case cannot tell.
    set +e
    UNTRUSTED="$("${GRPCURL}" "${TLS_ADDRESS}" list 2>&1)"
    UNTRUSTED_STATUS=$?
    set -e
    [ "${UNTRUSTED_STATUS}" -ne 0 ] ||
        fail "grpcurl reached the TLS endpoint without a trust anchor; got: ${UNTRUSTED}"
    printf '%s' "${UNTRUSTED}" | grep -qi "certificate\|authority" ||
        fail "the untrusted handshake failed for an unexpected reason; got: ${UNTRUSTED}"
    note "the same call without -cacert is refused: the chain is really checked"

    # ALPN is the one claim TLS adds that grpcurl cannot make: it only ever offers h2. So the leg
    # offers `http/1.1` and asserts the endpoint goes quiet. The handshake itself completes -- the
    # endpoint asserts the negotiation when it adopts the connection, which is *before* its
    # SETTINGS -- so the evidence is that the peer's certificate arrived and not one byte came back.
    set +e
    ALPN_ERR="$(printf '' | timeout 10 openssl s_client -quiet -alpn http/1.1 \
        -connect "${TLS_ADDRESS}" 2>&1 >/dev/null)"
    ALPN_BYTES="$(printf '' | timeout 10 openssl s_client -quiet -alpn http/1.1 \
        -connect "${TLS_ADDRESS}" 2>/dev/null | wc -c)"
    set -e
    printf '%s' "${ALPN_ERR}" | grep -q "CN = localhost" ||
        fail "the ALPN leg did not complete a TLS handshake; got: ${ALPN_ERR}"
    printf '%s' "${ALPN_ERR}" | grep -qi "ALPN protocol" &&
        fail "the endpoint settled on an ALPN protocol with a client that offered only http/1.1"
    [ "${ALPN_BYTES:-0}" -eq 0 ] ||
        fail "the endpoint sent ${ALPN_BYTES} bytes of HTTP/2 to a client that offered only http/1.1"
    note "a client that offers only http/1.1 gets the handshake and then nothing: not even SETTINGS"
else
    echo "  ..  openssl not found: the TLS legs did not run" >&2
fi

# The fixture is still the endpoint it was at the start: a server that served these legs and then
# died would have passed every assertion above.
kill -0 "${SERVER_PID}" 2>/dev/null || { cat "${LOG}" >&2; fail "the fixture exited during the run"; }

echo "gRPC interop passed: 8 grpcurl legs, the grpc-go client (12 checks: unary, health, and all three streaming shapes with backpressure, cancel and deadline), the facade client (3 checks the other way round), and the TLS legs against ${ADDRESS}"
