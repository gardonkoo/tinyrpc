# Architecture

How the pieces of tinyrpc fit together: the repository layout, the reactor
and its completion backends, connections, the thread and memory pools, the
timer wheel and graceful shutdown. The invariants behind these decisions —
ownership, error propagation and backpressure — are in [design.md](design.md).

## Repository layout

```text
include/tinyrpc/          public headers; cmake/headers.txt marks the public set
  tinyrpc.hpp             umbrella header, the only include consumers need
  detail/                 implementation headers, included once by src/ or inlined
  constants.hpp           protocol constants and hard limits
  version.hpp             release number, parsed by CMake
  error_code.hpp          ErrorCode enumeration
  expected.hpp            Expected<T, E> result type (no exceptions)
  util/ codec/ config/    buffers, endian/varint/frame codec, INI and JSON parsers
  idl/                    field types, descriptors, schema and code generator
  log/ concurrency/       asynchronous logger, bounded thread pool
  memory/ timer/          fixed block pool, hashed timing wheel
  governance/             backend nodes, health isolation, load balancers
  rpc/                    RpcServer, RpcChannel and the client facade
  net/                    reactor, sockets, connections, resolver
  http/ http2/            HTTP/1.x data plane, HTTP/2 and gRPC bridge
  registry/ metrics/      service registry, metrics sinks
  trace/ audit/ compress/ tracing pipeline, call audit, compressor registry
src/                      compiled core: config, idl, rpc, TLS and compressor units
tools/idlc/               IDL compiler executable (.idl -> typed C++ header)
bench/ fuzz/ tests/       google-benchmark suites, fuzz entry points, unit tests
cmake/                    dependency pins and cmake/support_matrix.json
scripts/                  build, packaging, conformance and coverage gates
vcpkg/                    overlay port with header-only, compression and tls features
examples/                 sample INI and JSON configuration read by the tests
```

Only `include/tinyrpc/` is installed. `cmake/headers.txt` records which headers are
public, and `scripts/check_packaging_metadata.sh` fails if a public header escapes the
umbrella boundary or an internal header leaks into the install set. The compiled core
in `src/` and the header-only mode are the same sources: `TINYRPC_HEADER_ONLY=ON`
inlines the units instead of archiving them, as described in
[compiled_core.md](compiled_core.md).

## Thread pool

```cpp
#include <tinyrpc/tinyrpc.hpp>

tinyrpc::ThreadPool pool;                       // 2..64 workers, bounded queue
pool.start();
const auto queued = pool.submit([] { /* business work */ });
if (!queued.has_value()) {
    // THREAD_POOL_NOT_RUNNING or RESOURCE_EXHAUSTED: shed load, never block IO
}
pool.stop();                                    // drains accepted tasks
```

`submit()` never blocks: the task queue is a bounded lock-free MPSC ring, and a
full queue fails fast with `RESOURCE_EXHAUSTED` so reactor threads are not
stalled by slow consumers. The pool keeps `min_workers` threads, grows one at a
time when the backlog is at least twice the worker count (up to `max_workers`),
and retires surplus workers after `idle_timeout_ms` without work. Exceptions
thrown by a task are counted in `failed_count()` and do not kill the worker.
`submit()` before `start()` or after `stop()` returns `THREAD_POOL_NOT_RUNNING`.
Submitting concurrently with `stop()` is not supported: `stop()` drains only the
tasks accepted while it was running.

## Memory pool

```cpp
#include <tinyrpc/tinyrpc.hpp>

tinyrpc::MemoryPool pool;                       // 1024 preallocated, 65536 cap
auto block = pool.acquire();                    // Expected<MemoryBlock>
if (!block.has_value()) {
    // RESOURCE_EXHAUSTED: every block is checked out and the cap is reached
}
block->data()[0] = 0x42;
const tinyrpc::BufferView view = block->view();
// MemoryBlock returns the block on scope exit; release() returns it early.
```

Blocks are fixed at `MEMORY_POOL_BLOCK_SIZE` (4 KiB) and handed out from groups
of `MEMORY_POOL_BLOCK_GROUP_SIZE` blocks, so the free list only carries a compact
index. The index list is a Treiber stack with a tagged head counter against ABA;
each block keeps a magic marker, so a double release is rejected with
`MEMORY_POOL_INVALID_BLOCK` and counted in `invalid_release_count()` instead of
corrupting the list. Groups are preallocated and appended on demand under a short
mutex until `max_blocks`; beyond that `acquire()` fails fast rather than growing
without bound. Payloads larger than one block must not use the pool.

## Reactor

```cpp
#include <tinyrpc/tinyrpc.hpp>

tinyrpc::DefaultReactor reactor;
reactor.open();
auto listener = tinyrpc::create_tcp_listener("127.0.0.1", 9000);
reactor.add(listener->get(), &handler, tinyrpc::EventMask::READABLE | tinyrpc::EventMask::EDGE);
reactor.run();                                  // blocks until reactor.stop()
```

The reactor is edge triggered and single threaded: one instance per IO thread,
`add()` / `modify()` / `remove()` stay on that thread, and only `stop()` may be
called from elsewhere. `DefaultReactor` is `EpollReactor` on Linux,
`KqueueReactor` on macOS and BSD, and `PollReactor` on other POSIX Unix systems.
A callback returns `false` to have the reactor unregister
the descriptor; the handler stays owned by its caller. Reactor errors and hang-ups
route to `handle_error()`, and writable readiness is delivered before readable
readiness for the same event.

`include/tinyrpc/net/socket.hpp` wraps the syscalls the reactor needs: non-blocking
listener creation with `SO_REUSEADDR`, `accept_socket()` with `TCP_NODELAY`, bounded
`connect_tcp()`, `bound_port()` for ephemeral ports, and a `read_available()`
drain helper. The socket helpers are POSIX; Linux selects epoll, macOS and BSD
select kqueue, and other POSIX systems use `poll()`.

## Connections

```cpp
#include <tinyrpc/tinyrpc.hpp>

tinyrpc::DefaultReactor reactor;
reactor.open();
tinyrpc::ConnectionManager manager(reactor, [](tinyrpc::Connection& connection,
                                               const tinyrpc::codec::Frame& frame) {
    tinyrpc::codec::FrameHeader reply;
    reply.type = tinyrpc::codec::MessageType::UNARY_RESPONSE;
    reply.request_id = frame.header.request_id;
    return connection.send_frame(reply, frame.service_name, frame.method_name, frame.payload)
        .has_value();
});
manager.start("127.0.0.1", 9000);
reactor.run();                                  // blocks until reactor.stop()
```

`Connection` drains the socket, decodes frames incrementally, keeps incomplete
tails buffered, and hands each complete frame to the callback. A malformed frame
header, an oversized frame announcement or a recv error closes the connection
instead of desynchronizing the stream. Writes are attempted inline and only fall
back to `EPOLLOUT` when the socket buffer is full; the write backlog is capped.

`ConnectionManager` owns the listener and the accepted connections and drives
all time based work from a `TimerWheel`. Every connection receives its own idle
deadline, and peers that closed themselves are reaped by a periodic wheel timer;
a single low frequency timerfd only advances the wheel, so no per tick table
scan happens. The manager enforces `max_connections` (extra peers are accepted
and immediately closed) and exposes atomic counters for accepted, rejected and
idle-closed connections. An idle deadline is lazy: a connection that was active
when its deadline fired is simply rescheduled for the remaining time. Lifecycle
events (listening endpoint, rejected peers, idle evictions) are written through
the async logger.

## Timers

```cpp
#include <tinyrpc/tinyrpc.hpp>

tinyrpc::TimerWheel wheel;                      // 512 slots x 100 ms
const std::uint64_t id = wheel.schedule(3000, [] { /* deadline hit */ });
wheel.cancel(id);                               // no-op once fired
wheel.advance(now_ms);                          // from one reactor tick
```

The wheel is driven by an explicit monotonic millisecond clock, so tests and the
reactor share the same code path. Delays longer than one round (`slots * tick`)
survive in their slot and fire on a later round, and a clock jump of a full round
scans every slot so nothing is stranded. Callbacks run after their slot is
detached, which makes scheduling and cancelling timers from inside a callback
safe.

## Graceful shutdown

`RpcServer::shutdown(grace)` marks the server as draining, waits up to `grace`
for requests that are already inside a handler to finish and write their
response, then stops the reactor pool and joins its threads. Requests arriving
while draining are answered with `OVERLOADED` instead of being dropped. The call
is idempotent.

```cpp
server.start("0.0.0.0", 9000);
server.start_background();
// ... serve ...
server.shutdown(std::chrono::seconds(5));
```

`HttpServer::drain(grace)` and `AdminServer::drain(grace)` do the same for the
admin plane: stop taking new work, wait for responses that are already being
written and answer late requests with `503`. The HTTP server never owns its
reactor: `stop()` unregisters descriptors and frees connections, so it must run
on the reactor thread or after the event loop exits, never while the loop is
still dispatching the same connections.

Two caveats worth knowing:

- A synchronous handler that outlives the grace window is logged
  (`graceful shutdown timed out with N request(s) in flight`) and still delays
  the join, because nothing can interrupt it: it owns the thread it started on,
  reactor or worker.
- The reactor now arms its running flag in `open()`, so a `stop()` that races the
  `run()` thread's start can no longer be lost. That race used to leave a
  reactor parked in `epoll_wait()` forever, which is what made test runs
  intermittently hang.
