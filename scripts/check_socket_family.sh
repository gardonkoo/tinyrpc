#!/usr/bin/env bash
# Fail the build when an address family -- or the raw socket io itself -- escapes the seam.
#
# Usage: scripts/check_socket_family.sh [paths...]
#
# `tinyrpc/net/socket.hpp` is the one place that decides what a family is: it parses a
# literal, binds, listens, connects, accepts, and reports a peer. Everything above it holds
# a `SocketAddress` and asks questions like `is_ipv4()`, so there is exactly one answer to
# "what does this tree mean by v4" -- and adding v6 was a change to one file plus the
# backends, not a search across the tree.
#
# That property is not self-enforcing. A new call site can spell `AF_INET` again, or keep a
# `sockaddr_in` of its own, and it will still compile and still pass its tests: it just
# quietly becomes a second opinion about the address family, which is exactly the shape of
# bug #165 existed to remove. A reviewer reading a diff can miss one of these; this gate
# cannot. It is deliberately lexical, because the mistake is lexical.
#
# The allowance list is short and each entry has a reason:
#   - `net/socket.hpp` is the seam, so it must speak both spellings.
#   - `net/internal/` is the platform ABI: the Windows poll reactor and the IOCP driver
#     build listeners and AcceptEx sockets with the Winsock structures by definition, and a
#     v4-mapped check is spelled differently by the two header sets.
#   - `tests/` may name a family on purpose: a test asserting `family() == AF_INET` is what
#     proves the seam answers the right thing, and refusing that would push the assertion
#     into a string comparison of the very text the check exists to keep central.
# Everything else -- `src/`, the rest of `include/`, and `examples/` -- holds no such need.
#
# Exit status is 0 when nothing leaked, 1 when something did, so it runs unchanged in CI
# and in a pre-commit hook. Extra paths narrow the check for a local run.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${root}"

# The spellings that imply "this code knows which family it is talking about". Both the
# family constants and the structure names are listed: a file that builds a sockaddr_in has
# taken over the decision even if it never mentions AF_INET.
pattern='\b(AF_INET6?|sockaddr_in6?|in6?_addr|sin6?_addr)\b'

# Paths the seam owns outright, as grep -v -E patterns anchored at the repository root.
# The optional leading "./" covers a caller that scans "./include" instead of "include".
allowed='^(\./)?(include/tinyrpc/net/socket\.hpp:|include/tinyrpc/net/internal/|tests/)'

search=(include src examples)
if [ "$#" -gt 0 ]; then
    search=("$@")
fi

present=()
for path in "${search[@]}"; do
    [ -e "${path}" ] && present+=("${path}")
done
[ "${#present[@]}" -gt 0 ] || { echo "check_socket_family: nothing to scan" >&2; exit 2; }

hits=""
if command -v grep >/dev/null 2>&1; then
    hits="$(grep -rnIE "${pattern}" "${present[@]}" 2>/dev/null || true)"
fi
leaks="$(printf '%s\n' "${hits}" | grep -vE "${allowed}" || true)"
leaks="$(printf '%s\n' "${leaks}" | grep -v '^$' || true)"

if [ -n "${leaks}" ]; then
    echo "check_socket_family: an address family escaped the seam (include/tinyrpc/net/socket.hpp)" >&2
    printf '%s\n' "${leaks}" >&2
    echo >&2
    echo "Ask the seam instead: SocketAddress, family(), is_ipv4(), make_socket_address()," >&2
    echo "address_text(), without_v4_mapping(), network_text(), peer_text(fd). A family name" >&2
    echo "that belongs above this line belongs in a new seam function, not at the call site." >&2
    exit 1
fi

echo "check_socket_family: OK (${#present[@]} path(s) scanned, no family names outside the seam)"

# ---------------------------------------------------------------------------------------
# Second question, same seam: a call site that moves bytes or takes a connection itself.
#
# The family check above keeps "which family is this" in one file. This one keeps "how do I
# read, write or accept on this ABI" in the same file. A transport that calls recv() and send()
# behind a `#if` is the shape #165 removed: two copies of one function body, each of which has
# to be right on its own, and a new backend sees whichever copy its author read first.
#
# The allowed call sites are the seam and the platform ABI underneath it:
#   - `net/socket.hpp` is where recv_socket(), send_socket(), send_scatter_socket(),
#     accept_socket() and send_fin_before_close() live.
#   - `net/internal/` is the backends: winsock_poll_reactor's wake pair, the IOCP driver's
#     overlapped send, anything that must be spelled per ABI by definition.
#   - `tests/` may do it on purpose: reactor_test carries a fake Transport and
#     test_socket_compat keeps a second pair of helpers, both to check the real thing.
# `examples/` gets no allowance: an example that reads a socket directly is exactly the
# snippet a user copies into their server.
io_pattern='(^|[^[:alnum:]_]):(:(recv|send|accept)[[:space:]]*\(|:sendmsg[[:space:]]*\(|:WSASend[[:space:]]*\()'
io_allowed='^(\./)?(include/tinyrpc/net/socket\.hpp:|include/tinyrpc/net/internal/|tests/)'

io_hits=""
if command -v grep >/dev/null 2>&1; then
    io_hits="$(grep -rnIE "${io_pattern}" "${present[@]}" 2>/dev/null || true)"
fi
io_leaks="$(printf '%s\n' "${io_hits}" | grep -vE "${io_allowed}" || true)"
io_leaks="$(printf '%s\n' "${io_leaks}" | grep -v '^$' || true)"

if [ -n "${io_leaks}" ]; then
    echo "check_socket_family: raw socket io escaped the seam (include/tinyrpc/net/socket.hpp)" >&2
    printf '%s\n' "${io_leaks}" >&2
    echo >&2
    echo "Ask the seam instead: recv_socket(fd, dst, cap), send_socket(fd, src, size)," >&2
    echo "send_scatter_socket(fd, parts, count), accept_socket(listener_fd)," >&2
    echo "send_fin_before_close(fd). A new primitive belongs in the seam next to these," >&2
    echo "not behind a second \`#if\` at the call site." >&2
    exit 1
fi

echo "check_socket_io: OK (${#present[@]} path(s) scanned, no raw socket io outside the seam)"
