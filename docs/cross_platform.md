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

The `Where` column is the tree at `4b0489a` and stays that way, because the point is what
blocked each target when the plan was written. Three of those rows have moved since: #165 put
`MSG_NOSIGNAL`, `sendmsg` + `iovec` and the Winsock scatter write into `net/socket.hpp`, so a
transport above the seam names none of them; and `accept4` is gone, because the seam accepts with
`accept()` and makes the socket non-blocking afterwards, which is what macOS and Windows need
anyway.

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
timer (`timerfd` → `EVFILT_TIMER`) and `accept4` (`accept` + `fcntl`). `MSG_NOSIGNAL` is handled per platform (`SO_NOSIGPIPE` on macOS). The implemented path is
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

## Windows status

The Windows platform layer and the upper network seam are in place and covered by CI:

- `SocketHandle` RAII wrapper, Winsock startup (`winsock.hpp`), and error
  mapping (`socket_error.hpp`).
- `IocpEventLoop` (completion port, timer queue, wake-up) and
  `IocpCompletionDriver` (`WSARecv` / `WSASend` / `AcceptEx` / `ConnectEx`).
- The backend choice is two build-time decisions, not one: the socket ABI
  (`TINYRPC_IO_POSIX` for file descriptors, `TINYRPC_IO_WINSOCK` for `SOCKET`
  handles) and the event model (`TINYRPC_IO_IOCP` completions, or one readiness
  reactor out of `TINYRPC_REACTOR_EPOLL`, `TINYRPC_REACTOR_KQUEUE`,
  `TINYRPC_REACTOR_POLL`, `TINYRPC_REACTOR_WINPOLL`). CMake maps
  `-DTINYRPC_IO_BACKEND=` onto both, so the socket layer never has to ask which
  event model is running.

  | `-DTINYRPC_IO_BACKEND=` | socket ABI | event model | platforms |
  | --- | --- | --- | --- |
  | `auto` | host default | host default | any supported platform |
  | `epoll` | POSIX fds | `EpollReactor` | Linux |
  | `kqueue` | POSIX fds | `KqueueReactor` | macOS, FreeBSD/NetBSD/OpenBSD/DragonFly |
  | `poll` | POSIX fds | `PollReactor` | every POSIX platform, and the Cygwin default |
  | `winpoll` | Winsock | `WinsockPollReactor` | native Windows, Cygwin |
  | `iocp` | Winsock | `IocpReactor` / `IocpEventLoop` | native Windows, Cygwin |

  Native Windows defaults to `iocp`. Cygwin defaults to `poll` and can opt into
  `iocp` or `winpoll`; both use Cygwin's bundled w32api Winsock headers and link
  `ws2_32`. One build exposes exactly one ABI - mixing file descriptors and Winsock
  handles in a translation unit is a compile error, as is an ABI without a matching
  event model.
- `IoDriver` / `IoResult` / `IoStatus` (`net/io_driver.hpp`) give the network state
  machines a platform-neutral vocabulary for bytes moved, would-block, interruption,
  peer close, fatal errors, readiness registration, timers and posted tasks.
- `NativeSocket` is `int` on POSIX builds and `SOCKET` on Winsock builds (iocp and
  winpoll alike). `Reactor`,
  `EventHandler`, `IoDriver` and `Transport` all use it, and the POSIX and Winsock
  implementations classify socket errors through the same helpers in `socket.hpp`.
- `ReactorIoDriver` (`net/internal/reactor_io_driver.hpp`) is the readiness implementation over
  a `Reactor` and owns platform error translation. `IoDriverHolder` keeps the existing
  `Reactor&` constructors working while callers pass an `IoDriver&`; when the reactor
  itself exposes an `IoDriver` through `Reactor::io_driver()`, it uses that driver
  directly.
- `Connection`, `ConnectionManager`, `PeriodicTimer`, `HttpServer`, `Http2Server`,
  `ProtocolMux` and `AdminServer` route stream reads/writes, interest changes, timers,
  accept and posted tasks through the driver seam. `RpcServer` reaches the seam through
  its `ConnectionManager` and its owned `DefaultReactor` resolves to `IocpReactor` on
  native Windows.
- `IocpIoDriver` (`net/internal/iocp_io_driver.hpp`) implements `IoDriver` over
  `IocpEventLoop` and `IocpCompletionDriver`: `AcceptEx` prepares accepted sockets,
  `WSARecv` delivers read completions, `WSASend` drains a bounded driver-owned write
  queue, and timers run on the loop timer queue. `IocpReactor`
  (`net/internal/iocp_reactor.hpp`) exposes that completion path through the existing `Reactor`
  facade, so `RpcServer` and `ConnectionManager` run their server data path on IOCP
  completions instead of `WSAPoll` readiness.
- `socket.hpp` (including the `WSASend` scatter write), `PlainTransport`, the TCP
  resolver, the HTTP/1 and HTTP/2 clients, and all accept loops use the shared
  `NativeSocket` helpers instead of POSIX headers or `errno` directly. `PlainTransport`
  itself holds no platform branch: `read`, `write`, `write_scatter` and the graceful close
  are five calls into that header.
- `WinsockPollReactor` (`net/internal/winsock_poll_reactor.hpp`) is the `WSAPoll`
  readiness model over Winsock, selectable with `-DTINYRPC_IO_BACKEND=winpoll`. It
  keeps the same level-triggered edge latch as `PollReactor` and wakes a parked loop
  through a loopback socket pair instead of `Wakeup`, which is POSIX-only. It is not
  the native Windows default, and the reasons are properties of `WSAPoll`: it cannot
  report a failed non-blocking connect, so `wait_socket_ready()` falls back to
  `select()` on Winsock, and a readiness build has no driver-owned buffers, so the
  TLS hook path that `IocpIoDriver` uses is unused there. Use `iocp` when completions
  matter; use `winpoll` to keep one readiness-driven data path on every platform.
- CI jobs build the compiled core archive and run the full `tinyrpc_tests` gtest suite
  together with `tinyrpc_platform_tests` and the end-to-end `tinyrpc_windows_smoke` RPC
  roundtrip with MSVC, MinGW (UCRT64) and all three Cygwin backends (`poll`, `winpoll`,
  `iocp`), which share one cached Cygwin installation. The tests reach
  sockets through `tests/test_socket_compat.hpp`, so the same suite runs on POSIX and
  Windows. All tinyrpc libraries remain static; the TLS provider ABI intentionally has no
  DLL export macros.
- Conan accepts all ten platforms declared in `cmake/support_matrix.json`, including the
  `Cygwin -> CYGWIN` mapping; Windows and Cygwin support the core, compression and TLS
  components (linking `ws2_32` on Windows). All tinyrpc libraries remain static, and the
  TLS provider ABI intentionally has no DLL export macros.
