# Cross-platform plan

This is the plan issue [#88](https://github.com/gardonkoo/tinyrpc/issues/88) describes,
kept in the tree and corrected against `4b0489a`. The platform analysis survived; the work
list did not, because the tree grew a whole HTTP/2 module after the issue was written and
that module is now one of the consumers the seam has to cover.

## 1. What actually blocks each target

| Dependency | Where (on `4b0489a`) | glibc Linux | macOS | Windows |
| --- | --- | :--: | :--: | :--: |
| `epoll_*`, raw `EPOLL*` bits | `net/epoll_reactor.hpp`; 22 uses across `connection`, `connection_manager`, `rpc_server`, `http_server`, `protocol_mux`, `http2/server` | yes | **no** | **no** |
| `eventfd` | `net/epoll_reactor.hpp:73` | yes | **no** | **no** |
| `timerfd` | four separate clocks (see below) | yes | **no** | **no** |
| `accept4` + `SOCK_NONBLOCK` | `net/socket.hpp:130` | yes | **no** | **no** |
| `MSG_NOSIGNAL` | `net/transport.hpp` | yes | yes | **no** |
| `sendmsg` + `iovec` | `net/transport.hpp` | yes | yes | **no** |
| `errno`, `EAGAIN`, `EINTR` | 12 files | yes | yes | `WSAGetLastError` |
| `int fd_` in `FdGuard` | `util/fd_guard.hpp`, used by 18 files | yes | yes | `SOCKET` |
| `__attribute__((weak))` | `src/tls_registry.cpp` | yes | yes | **MSVC no** |
| non-Linux rejected | `conanfile.py:89` | fine | **refuses** | **refuses** |

Four things the issue could not have known, all of which make the seam larger:

* **`http2/` exists.** `http2/server.hpp` (1,209 lines), `http2/client.hpp` (616) and
  `http2/hpack.hpp` (521) all hold an `EpollReactor&` and OR raw `EPOLLET` into `add()`.
  The reactor seam has seven consumers, not the four the issue lists.
* **`PeriodicTimer` already exists, four times over.** `net::PeriodicTimer` is public and
  reusable; `http::HttpPeriodicTimer`, `http::ProtocolMux::PeriodicTimer` and
  `http2::PeriodicTimer` are three private copies of it. The work is "keep one, delete
  three", not "merge two".
* **CI is a 12-leg matrix.** Adding a platform is now a job, not a leg of the existing
  axes, and two more legs of `tidy`/`iwyu` would run the analysers on a toolchain their
  version assertions (`scripts/tidy.sh` pins 18, `scripts/iwyu_check.sh` pins 0.21) were
  never measured against.
* **`install(TARGETS ...)` already exports every archive.** Nothing to fix there.

## 2. Tiers

**Tier 1 — Debian, CentOS, any glibc Linux: no source change.** C++17 needs GCC 8+; Debian
11/12, CentOS Stream 9 and Ubuntu 22.04 all clear it. CentOS 7 would need `devtoolset`, and
that is a documented toolchain floor rather than a port. The work is two CI jobs that run
`cmake` + `ctest` only, and a comment in `conanfile.py` naming the floor.

**Tier 2 — macOS: a kqueue reactor plus three abstractions.** POSIX sockets stay. The
readiness contract maps cleanly onto `kevent`; what has to be abstracted is the reactor
itself, the cross-thread wakeup (`eventfd` → `EVFILT_USER` or a self-pipe), the periodic
timer (`timerfd` → `EVFILT_TIMER`) and `accept4` (`accept` + `fcntl`). `MSG_NOSIGNAL` and
`SO_REUSEPORT` are handled per platform (`SO_NOSIGPIPE` on macOS). The implemented path is
`net/kqueue_reactor.hpp` with a self-pipe `Wakeup`, `Reactor::add_timer`/`remove_timer`
using `EVFILT_TIMER`, and a `macos / clang` CI job.

**Tier 3 — Windows: a transport rewrite, and the only completion model in the plan.** epoll
and kqueue both report readiness, so `Connection`'s "try the write, arm `EPOLLOUT` only when
the socket is full" survives the port to either. IOCP reports completion instead, so that
state machine has no meaning there. `SelectReactor` over `WSAPoll` matches the current
semantics and is the short-term answer; `IocpReactor` is a project of its own and is the
largest single piece in either plan. Tier 3 also needs `WSAStartup`, which wants a place in
a `.cpp` to live — one of the reasons the compiled core comes first.

## 3. Order

The prerequisite is the same for every target: `EpollReactor` must become an interface.
Today it is a concrete type in seven files' signatures and members, so no alternative can be
slotted in without editing every consumer.

The seam lands in two slices, and they are two because the net layer is self-contained:

* **2a** introduces `net/reactor.hpp` (`EventMask{READABLE, WRITABLE, EDGE, HANGUP}`),
  makes `EpollReactor` implement it, and switches `Connection`, `ConnectionManager`,
  `AcceptHandler` and `PeriodicTimer` to `Reactor&`. This lands and stays green on its own:
  the servers still hold an `EpollReactor` and pass it where a `Reactor&` is wanted.
* **2b** switches the five server files, replaces the 22 raw `EPOLL*` uses with `EventMask`
  bits, and adds `accept_socket()`. This is the slice that makes a second backend possible.

Then `Wakeup` and the single `PeriodicTimer` (slice 3), then macOS (slice 7), then Windows
(slice 8, not scheduled). The full table is in `compiled_core.md`.

## 4. Why not Windows first

Windows is the expensive one and the only tier that conflicts with the current readiness
architecture. It needs the `Reactor` interface from step 2b and a place for `WSAStartup`
from the compiled core. Starting it before either exists means writing the transport twice.