#!/usr/bin/env bash
# Prove that IPv6 works, rather than skipping everywhere.
#
# Usage: scripts/v6_gate.sh --build-dir <build-tree> [--binary <path>] [--filter <gtest filter>]
#
# Every v6 case in the suite starts by asking whether this host has a v6 loopback, and
# skips when it does not. That is the right behaviour for a developer machine and for the
# platform legs that cannot carry v6, but it makes a green build compatible with "v6 has
# never run": the whole surface #165 added would report PASSED while testing nothing. So
# one leg runs this gate instead of trusting the summary line: the loopback is probed
# first, the cases are run, and a single SKIPPED line fails the job -- with the names, so
# the reason is a missing kernel feature and not a mystery.
#
# The probe goes around the library on purpose. If `create_tcp_socket(AF_INET6)` fails, the
# question this gate asks is whether the host could have carried it at all; a Python socket
# answers that without depending on the code under test.
#
# The default filter is the v6 surface: the round-trip cases, the TLS identity cases, the
# socket seam cases, the peer-key aggregation cases, the resolver and the trace-config
# cases. A case that needs no v6 loopback still belongs here -- it is the same feature.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${root}"

build=""
binary=""
filter='*V6*:*Ipv6*:*IPv6*:*Mapped*'

usage() {
    echo "usage: scripts/v6_gate.sh --build-dir <build-tree> [--binary <path>] [--filter <gtest filter>]" >&2
    exit 2
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --build-dir) build="${2:-}"; shift 2 ;;
        --binary) binary="${2:-}"; shift 2 ;;
        --filter) filter="${2:-}"; shift 2 ;;
        -h|--help) usage ;;
        *) echo "v6_gate: unknown argument: $1" >&2; usage ;;
    esac
done

if [ -z "${binary}" ]; then
    [ -n "${build}" ] || usage
    binary="${build}/tests/tinyrpc_tests"
fi
[ -x "${binary}" ] || { echo "v6_gate: ${binary} is not an executable test binary" >&2; exit 2; }

diagnose() {
    echo "v6_gate: $*" >&2
    echo "--- what this host has ---" >&2
    (ip -6 addr show dev lo 2>&1 || ifconfig lo0 2>&1 || true) >&2
    (grep -E '(^| )::1( |$)' /etc/hosts 2>&1 || echo "/etc/hosts: no ::1 entry") >&2
    (sysctl net.ipv6.conf.lo.disable_ipv6 2>&1 || true) >&2
}

# Ask the host, not the library. A kernel with IPv6 compiled out, a container with the
# loopback down and a runner with `disable_ipv6=1` all answer the same way here.
if ! python3 - <<'PY' >/dev/null 2>&1
import socket

probe = socket.socket(socket.AF_INET6, socket.SOCK_STREAM)
try:
    probe.bind(("::1", 0))
finally:
    probe.close()
PY
then
    diagnose "this host cannot bind ::1, so the v6 cases would skip and prove nothing"
    exit 1
fi

report="$(mktemp)"
trap 'rm -f "${report}"' EXIT

set +e
"${binary}" --gtest_filter="${filter}" 2>&1 | tee "${report}"
status="${PIPESTATUS[0]}"
set -e

skipped="$(grep -c '^\[  SKIPPED \]' "${report}" || true)"
ran="$(sed -n 's/^\[==========\] Running \([0-9][0-9]*\) tests\? from .*/\1/p' "${report}" | head -1)"
ran="${ran:-0}"

if [ "${status}" -ne 0 ]; then
    echo "v6_gate: the v6 cases failed (exit ${status})" >&2
    exit "${status}"
fi
if [ "${skipped}" -ne 0 ]; then
    echo "v6_gate: ${skipped} v6 case(s) skipped on a host that can bind ::1 -- the gate exists" >&2
    echo "v6_gate: so that this job cannot pass without v6 running. Which ones:" >&2
    grep '^\[  SKIPPED \]' "${report}" >&2
    exit 1
fi
if [ "${ran}" -eq 0 ]; then
    echo "v6_gate: the filter '${filter}' matched no case; a gate that runs nothing is not a gate" >&2
    exit 1
fi

echo "v6_gate: OK (${ran} v6 case(s) ran, 0 skipped)"
