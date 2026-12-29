# Design

This document describes the architecture, threading model, ownership rules,
error propagation and backpressure strategy of the base revision
(`feature/core-idl-pipeline` @ 3e25418). All numbers and behaviors are taken
from the headers under `include/tinyrpc/`; anything not implemented yet is
listed in `docs/security.md` under "Known gaps".

## 1. Layered structure

The core library is header only and has no external runtime dependency.
Sources are grouped by responsibility, and dependencies point strictly
downward: a layer may use the layers below it, but never the ones above.

### 1.1 Layer inventory

| Layer | Headers | Responsibility | Depends on |
| --- | --- | --- | --- |
| Base | `constants.hpp`, `error_code.hpp`, `expected.hpp`, `util/fd_guard.hpp`, `util/buffer.hpp`, `util/buffer_view.hpp`, `util/mpsc_queue.hpp` | Protocol constants, hard limits, `ErrorCode`, `Expected<T,E>`, RAII fd, byte buffers and views, bounded lock-free MPSC queue | — |
| Codec | `codec/endian.hpp`, `codec/varint.hpp`, `codec/zigzag.hpp`, `codec/frame.hpp` | Little-endian load/store, LEB128 varint, ZigZag, frame header and body encode/decode | Base |
| Config | `config/ini.hpp`, `config/json.hpp` | Bounded INI parser and restricted recursive-descent JSON parser | Base, `log` |
| Governance | `governance/circuit_breaker.hpp`, `governance/rate_limiter.hpp`, `governance/load_balancer.hpp`, `rpc/retry.hpp` | Circuit breaker, token bucket limiter, backend health isolation, latency measurement and P2C / round-robin balancing, retry policy and retry budget | Base, `log` |
| Timer | `timer/timer_wheel.hpp` | Single-threaded hashed timing wheel with explicit clock | Base |
| Concurrency | `concurrency/thread_pool.hpp` | Business thread pool with bounded queue, soft growth, idle reclaim | Base, `log`, `mpsc_queue` |
| Log | `log/logger.hpp` | Asynchronous logger: caller-side formatting, one background writer thread | Base, `mpsc_queue` |
| Net | `net/socket.hpp`, `net/epoll_reactor.hpp`, `net/transport.hpp`, `net/tls`, `net/connection.hpp`, `net/connection_manager.hpp` | Non-blocking socket helpers, an event-loop dialer, epoll reactor, an event-driven client connection (resolve, dial, TLS handshake and backpressure all on the loop), framed connection over a pluggable transport (plain TCP or TLS), connection lifecycle manager | Base, Codec, Timer, Log |
| HTTP | `http/http_message.hpp`, `http/http_server.hpp`, `http/admin_server.hpp`, `http/http_client.hpp` | Bounded HTTP/1.x request/response parsing, admin routes and dynamic config, plus a synchronous HTTP client with keep-alive reuse, resolution and an optional TLS context | Net, Config, Metrics |
| RPC | `rpc/rpc_channel.hpp`, `rpc/connection_pool.hpp`, `rpc/rpc_client.hpp`, `rpc/rpc_server.hpp`, `rpc/interceptor.hpp` | Synchronous client channel, per-node channel pool with optional global budget, client facade composing the governance layer, unary and streaming server with an opt-in dispatch pool, server-side interceptor chain | Codec, Net, Governance, Log, Metrics |
| IDL | `idl/field_type.hpp`, `idl/descriptor.hpp`, `idl/schema.hpp`, `idl/dynamic_message.hpp`, `idl/parser.hpp`, `idl/loader.hpp`, `idl/binary_codec.hpp`, `idl/generator.hpp` | Schema model, descriptor-driven message codec, IDL parser and multi-file loader, code generator | Codec, Base |
| Metrics | `metrics/registry.hpp` | Counter/gauge/histogram registry with labels and Prometheus rendering | Base |

### 1.1.1 Transport seam

`Connection` does not touch the socket directly. It reads and writes through a
`net::Transport` (`include/tinyrpc/net/transport.hpp`), and the plain TCP
implementation is one `recv` / `send` pair with no buffering of its own. The
interface exists because a TLS record layer has exactly the shape the connection
already handles: a write may accept only part of what it was given, a read may
return less than asked for, and a buffering stream may still owe bytes after the
caller's backlog is empty (`pending_output()`).

The seam is deliberately one interface and one option:

- `Connection` takes a `std::unique_ptr<Transport>` and asks it for `fd()`, so
  epoll interest and edge re-arming stay where they are.
- `ConnectionManager::Options::transport_factory` builds the stream for an
  accepted descriptor; empty means plain TCP. A factory that returns nothing
  rejects the peer instead of handing the connection a dead descriptor.
- A stream that moved no bytes says why in its own vocabulary. `last_status()`
  returns an `IoStatus` when the transport knows (`WOULD_BLOCK`, `PEER_CLOSED`,
  ...) and nothing when the socket's error code is the only source of truth, and
  `plaintext_ready()` is false while the stream still owes work before plaintext
  may flow -- a TLS handshake. Nothing above the seam has to guess either from
  `errno`, which on Winsock is not even the right variable.
- Nothing in framing, the read buffer, the write backlog, backpressure or the
  timer wheel knows that transports exist.

TLS is one adapter per provider behind that seam. `TINYRPC_ENABLE_TLS` is on
by default; when it is on, both adapters are compiled and linked
(`src/tls_openssl.cpp`, `src/tls_mbedtls.cpp`), and runtime configuration picks
one through `net/tls/registry.hpp` (`TlsSettings::provider`, resolved from the
`[tls]` section of the startup INI, default `openssl`). `tls::make_context()` builds a
`Context` from `TlsSettings`, `Context::create(fd)` returns a `Session`, and
`tls::make_transport_factory()` turns a context into the
`std::function<std::unique_ptr<Transport>(FdGuard)>` that
`ConnectionManager::Options::transport_factory` and
`RpcChannel::set_transport_factory()` both take. No header outside
`net/tls/` names OpenSSL or mbedTLS: the adapters reach the libraries through
`net/tls/internal/provider_abi.h`, and a build with `TINYRPC_ENABLE_TLS=OFF`
links neither. The record layer is therefore a transport, not a protocol
feature — framing, backpressure, the write backlog and the timer wheel are
untouched by it.

### 1.2 Dependency rules

- `util/`, `constants.hpp`, `error_code.hpp` and `expected.hpp` are leaf
  components and must not include any other framework header.
- Codec never touches sockets, threads or logging sinks; it only works on
  byte ranges and returns `Expected`.
- The `net/` layer owns all file descriptors and reactor state. `rpc/` and
  `http/` build on top of it; they do not call syscalls directly.
- Net, RPC and HTTP run on Linux (epoll), macOS/BSD (kqueue), and other POSIX
  Unix systems (poll); the reactor selects the platform backend behind
  `net/default_reactor.hpp`.
- No layer includes a sibling in the same row unless explicitly listed
  above.

## 2. Thread model

### 2.1 Reactor

`DefaultReactor` selects `EpollReactor` on Linux, `KqueueReactor` on macOS and
BSD, and `PollReactor` on other POSIX Unix systems. All three are single-threaded
event loops:

- One reactor belongs to one IO thread. `run()` blocks on `epoll_wait()`,
  `kevent()` or `poll()` (edge triggered, up to
  `REACTOR_MAX_EVENT_COUNT = 256` events per wait,
  `REACTOR_POLL_TIMEOUT_MS = 100` ms poll timeout) and dispatches every ready
  descriptor on that thread. `PollReactor` uses level-triggered readiness for
  `READABLE` (handlers drain to EAGAIN) and latches write/hangup readiness until
  `modify()` re-arms it, so a suspended connection does not spin.
- `add()` / `modify()` / `remove()` must be called on the reactor thread.
  Only `stop()` may be called from another thread: it flips the atomic
  running flag and wakes the loop through the platform `Wakeup` descriptor
  (`eventfd` on Linux, a self-pipe on macOS, BSD and other POSIX systems).
- Event handlers return `false` to have the reactor unregister the
  descriptor; the owner then destroys the handler and closes the socket.
  A handler must not delete itself from inside a callback.
- `EPOLLERR` / `EPOLLHUP` route to `handle_error()`. When both writable and
  readable readiness are signalled for the same event, writable readiness
  is delivered before readable readiness.

### 2.2 Multi-reactor pool

`RpcServer` can own a reactor pool instead of borrowing one reactor:

- Constructing with a reactor count of `N` (1..`SERVER_MAX_ENDPOINT_COUNT =
  64`) creates `N` reactors, each driving its own thread. When `N > 1`, one
  listener is registered on the first reactor and every accepted connection is
  posted to the next reactor in round-robin order. The order comes from
  `tinyrpc::net::AcceptDispatcher`, which is deliberately separate from the
  client side `LoadBalancer`: one picks a reactor for an inbound connection,
  the other picks a `BackendNode` for an outbound call.
- All reactors share one immutable service table published behind an atomic
  pointer. Readers load the pointer and scan it without taking a lock; a
  registration builds a new table and retires the previous one, so
  registration stays possible while the pool serves traffic.
- **Handler thread**: with `RpcServer::Options::worker_count == 0`, the
  default, a registered handler is invoked directly on the reactor thread that
  received the frame. The handler must not block for long in that mode. Setting
  `worker_count`, or naming a service in `service_workers`, moves the handlers
  of that registration onto a bounded pool — see 2.3 and 2.3.1, and "Known
  gaps" in `docs/security.md` for what the pool does not solve.

### 2.3 Business thread pool

`ThreadPool` is a standalone business-task pool:

- Fixed floor of `min_workers` (default `THREAD_POOL_MIN_WORKER_COUNT = 2`),
  soft growth up to `max_workers` (default `THREAD_POOL_MAX_WORKER_COUNT =
  64`) when the backlog is at least twice the worker count, and idle workers
  are reclaimed after `idle_timeout_ms` (default 60000 ms) without work.
- The task queue is a bounded lock-free MPSC ring of
  `THREAD_POOL_MAX_PENDING_TASK_COUNT = 65536` slots. `submit()` never blocks:
  a full queue fails fast with `RESOURCE_EXHAUSTED` so IO threads are not
  stalled by slow consumers. Its consumer side is single by contract: one pop
  at a time, which the pool serialises under its state lock, so every worker
  may pop without the ring itself being multi-consumer.
- A task exception is contained per task: it is counted in `failed_count()`
  and does not kill the worker.
- A worker that cannot be started is not an error a submitter has to handle:
  `std::thread` reports that failure as an exception, and the pool keeps it to
  itself. The grow is skipped, the queue and the count stay as they were, and
  the only refusal a caller sees is the one it caused -- a full queue. A floor
  that cannot be started at all makes `start()` answer `RESOURCE_EXHAUSTED`
  instead of leaving a pool that accepts work no thread will run.
- `stop()` waits for the accepted tasks without a bound; `stop_for(timeout)`
  gives the running ones a deadline and then retires the pool. Called from
  inside one of the pool's own tasks, `stop()` cannot wait for the caller and
  instead closes admission and returns, leaving the queue to the other
  workers; the pool is not retired by that, and a later `start()` works. A retired pool
  accepts nothing, `start()` keeps answering `THREAD_POOL_NOT_RUNNING`, and the
  pool object may be destroyed while its last worker is still inside caller
  code: that worker owns the state the pool used to own and releases it when the
  handler returns. A handler that never returns therefore costs one thread, not
  the pool and not the shutdown of the process.
- `RpcServer` routes async services through a pool it owns
  (`RpcServer::Options::worker_count`, see 2.3.1). The pool is sized
  `min_workers == max_workers == worker_count`, so a burst waits in the bounded
  queue and is then rejected with `RESOURCE_EXHAUSTED` instead of growing the
  thread count behind the operator's back. With `worker_count == 0`, the default, no
  pool exists and every handler runs on the reactor thread.

#### 2.3.1 Async handler path

- The reactor thread decodes the frame, copies service, method and payload out
  of the connection read buffer (the frame's views alias it, and the buffer is
  reused as soon as the frame is consumed), and submits a closure to the pool.
- A `RequestContext` carries the reply path. `reply()` exchanges a
  `std::atomic<bool>`, so only the first answer for a request is forwarded and a
  handler that answers from both its success and its error path cannot put two
  frames on the wire.
- The completion posts back to the reactor that owns the connection and looks it
  up by id there: the socket, the endpoint counters and the metrics registry are
  only ever touched from that one thread. A peer that disconnected while the
  handler ran yields `NOT_FOUND` and the reply is dropped.
- Queueing and handler time are two observations for async requests. The worker
  stamps the moment it picks the task up, so
  `tinyrpc_rpc_queue_seconds{endpoint}` covers dispatch to that stamp and
  `tinyrpc_rpc_endpoint_handler_seconds` / `tinyrpc_rpc_handler_seconds` cover
  the stamp to the completion. A pool that is too small therefore shows up as
  queueing growth instead of inflated handler latency. The stamp is an atomic
  shared between the task and the completion, because a handler may answer from
  a thread of its own.
- Each connection has an in-flight window of
  `SERVER_MAX_INFLIGHT_PER_CONNECTION` async requests (see 5.2). Dispatch fills
  a slot, the answering completion releases it; when the window is full the
  decode loop stops and the connection drops `EPOLLIN`, so the peer sees TCP
  backpressure instead of an ever growing queue. Requests are never dropped
  because of the window.
- `inflight` is incremented on dispatch and decremented in the completion, both
  on the reactor thread, so `shutdown()` waits for an async request exactly as
  it waits for a synchronous one. `stop()` is the hard path: it stops the pool
  first, then the reactors, and replies still inside a handler are lost.

### 2.4 Timer wheel

`TimerWheel` is single threaded and clock driven:

- A `ConnectionManager` owns one wheel (`TIMER_WHEEL_SLOT_COUNT = 512`
  slots, `TIMER_WHEEL_TICK_MS = 100` ms) and a low-frequency `timerfd`
  whose tick calls `wheel.advance(now_ms)` on the reactor thread.
- The wheel has no clock of its own: it is handed its origin once, where the
  owning manager starts its timer, and is advanced in that same timeline. It
  refuses to arm a timer before it has an origin, and gives the origin once --
  a second start leaves it alone, so a wheel that outlived a stop still fires
  the deadlines armed against the first one.
- All wheel callbacks therefore run on that reactor thread. Delays longer
  than one wheel round are carried over to a later round; a clock jump of a
  full round scans every slot so no deadline is stranded.
- Callbacks may schedule or cancel timers: each slot is detached before its
  entries run, which makes re-entrant scheduling safe.
- Two users share that wheel today: idle connection deadlines, and the per-request
  deadline of an async handler (`ConnectionManager::schedule_timer` /
  `cancel_timer`). The request timer is armed when the frame is dispatched and
  cancelled when the request answers, so a normal completion leaves nothing on the
  wheel; resolution is one tick, which is why a client deadline is enforced to
  within about 100 ms rather than exactly.
- Because callbacks run on the reactor thread, a synchronously blocking handler
  also delays deadline expiry for every connection on that reactor. That is
  inherent to a single-threaded event loop: blocking work belongs on the pool.

### 2.5 Logger

`AsyncLogger` splits formatting and writing:

- The calling thread formats the record (timestamp, level, thread token,
  file/line, message; the message is truncated to
  `LOG_MAX_MESSAGE_LENGTH = 1024`) and pushes the formatted string into the
  bounded MPSC queue (`LOG_RING_BUFFER_CAPACITY = 8192`).
- One background writer thread drains batches (up to
  `LOG_BATCH_FLUSH_COUNT = 256` records, woken every `LOG_FLUSH_INTERVAL_MS =
  200` ms) and writes to stderr or the owned file sink.
- Before `start()` and after `stop()`, records are written synchronously on
  the caller thread, so the logger is never silently lossy outside its active
  window. `flush()` is a barrier that waits for accepted records to reach
  the sink.

### 2.6 HTTP server reuse and HTTP client

The HTTP layer has two sides:

- **`HttpServer`** (`http/http_server.hpp`) is the reactor driven admin
  server. Each accepted connection runs a small request/response state
  machine on the reactor thread: bytes are drained incrementally, a complete
  request is dispatched, and after the response is written any bytes already
  buffered are parsed for the next request; incomplete bytes stay buffered
  until the rest arrives. Reuse is negotiated per request: HTTP/1.1 keeps the
  connection alive by default, HTTP/1.0 closes by default, and an explicit
  `Connection: close` / `Connection: keep-alive` overrides the default. The
  connection is closed once either the idle `TimerWheel` deadline
  (`keep_alive_idle_timeout_ms`) fires or
  `max_requests_per_connection` is reached; the closing response carries
  `Connection: close`. `Options::keep_alive_enabled = false` restores the
  legacy one-request-per-connection mode. `AdminServer` sits on top of it and
  owns the exposure policy: it refuses to bind outside the loopback interface
  unless `allow_remote` and an `auth_token` are both configured, and guards
  `/metrics` and `/admin/*` with `Authorization: Bearer` (constant time compare,
  `401` with `WWW-Authenticate` otherwise). `/health` stays public because its
  answer is a constant; `protect_health` puts it behind the token too.
- **`HttpClient`** (`http/http_client.hpp`) is the client half. It is a
  synchronous, blocking call: one request owns one dialed connection, the
  socket is kept non-blocking and every wait (connect, write, read) is bounded
  by its own deadline in `HttpClientOptions`. Failures travel through
  `Expected<T, ErrorCode>`; the client never throws. It refuses request bodies
  it cannot frame with a `Content-Length` and `101 Switching Protocols` answers
  with `HTTP_PROTOCOL_UNSUPPORTED`; it reuses a kept-alive connection
  (`reused_request_count()`), resolves the host through the shared `Resolver`
  and tries every dialable address in order, and takes an optional TLS context
  that wraps the socket without changing any HTTP code above it.

## 3. Ownership and RAII conventions

### 3.1 File descriptors

- `FdGuard` (`util/fd_guard.hpp`) owns a POSIX fd. Its destructor calls
  `close()`; `release()` gives up ownership and returns the raw fd,
  `reset(fd)` closes the current fd and takes ownership of the new one.
- Fd guards are move-only, never copied. Early returns and error paths
  therefore cannot leak a socket or eventfd.
- The reactor, listener, accepted connections and the wake/clock fds all
  hold their fds through `FdGuard`.

### 3.2 Connections

- A server-side `Connection` is owned by its `ConnectionManager` through a
  `std::unique_ptr` stored in the connection map.
- The connection holds its socket `FdGuard`, an incremental read `Buffer`
  (`in_`) and a write backlog `Buffer` (`write_`).
- `close()` is idempotent: it marks the connection closed, removes the fd
  from the reactor before releasing the guard, and clears both buffers.
- The client half, `RpcChannel`, holds no descriptor at all: the one its connection
  owns belongs to the channel's own loop thread, started with the first frame and
  joined when the channel dies (see 4.4). `close()` therefore hands the teardown to
  that thread instead of releasing anything here, and the destructor closes and then
  joins it.

### 3.3 Buffers and views

- `Buffer` owns a `std::vector<std::uint8_t>` storage. `view()`,
  `as_string_view()` and `to_string()` expose the bytes without copying.
- `BufferView` is a non-owning, immutable byte range. It is the zero-copy
  currency of the codec: frame fields, service/method names and payloads
  are passed as views.
- Lifetime rule: a view produced from a `Buffer` stays valid until the
  owner buffer is modified or destroyed. Decoded `Frame` views point into
  the caller's input buffer; they must not outlive it.
- `Buffer::consume(n)` drops the first `n` bytes, used after a decoded
  frame has been dispatched.

### 3.4 Pooled handles

- `ConnectionLease` is a move-only RAII handle over a pooled `RpcChannel`.
  When the lease dies, the channel returns to the idle queue; a disconnected
  channel is closed instead of parked, so a broken peer never re-enters the
  idle queue.
- `SharedChannelPool::Loan` is the same idea for a channel that stays where it
  is: it reserves one in-flight slot and keeps the channel alive for the length
  of one call, while the pool keeps its own reference so the next caller finds a
  socket that is already warm. The borrower therefore does not own the channel,
  which is why an entry with a loan on it is never retired, and why every drop
  happens on an entry no loan holds. Which call takes a loan and which takes a
  lease is in [rpc_usage.md](rpc_usage.md#client-connection-pool).

## 4. Error propagation

### 4.1 Result type

All framework failures travel through `Expected<T, ErrorCode>` (or the
`Expected<void, ErrorCode>` specialization):

- Constructing from a value means success; constructing from an `ErrorCode`
  means failure. `has_value()` / `operator bool` report which side holds.
- `value()` on an error, or `error()` on a value, terminates the process;
  call sites must check `has_value()` first. `make_ok()` and `make_error()`
  build the two sides explicitly.
- Business code paths do not rely on C++ exceptions, and nothing a handler or an
  interceptor throws escapes the dispatch boundary. Exceptions are contained at
  three points: `ThreadPool` task bodies (see 2.3), the RPC dispatch boundary
  (synchronous, async and stream handlers, plus the interceptor chain around
  them), and `run_completion_hooks()`. A contained dispatch failure is answered
  rather than dropped: a unary call gets one reply, an async call settles through
  the same completion path as a handler's own answer, and a stream gets a single
  `STREAM_END` carrying `INTERNAL_ERROR`. Containment is the last line of defence
  and not a licence — a handler that throws is a bug in the handler. Framework
  code never propagates an exception out of an IO callback, and allocator
  behaviour remains the one place where an exception is not caught.
- One call has one terminal state. The reply-once gate decides which exit wins —
  the handler's own answer, an admission or interceptor refusal, a queue refusal,
  a caller cancel, a peer close, a `shutdown(grace)` retirement or a deadline
  timer — and the winner settles the call: completion hooks, latency and outcome
  metrics, the audit line a stream writes, the trace span, the per-connection
  window slot and any limiter slot a link holds. The loser is a silent no-op, so a
  handler that outlives its call cannot write a second answer or be accounted
  twice.

### 4.2 Error codes

`ErrorCode` (`error_code.hpp`) is a `std::uint16_t` enum grouped by domain:
generic argument/state errors (0..7), buffer and parsing errors (20..25),
frame protocol errors (40..42), configuration errors (60..64), network and
IO errors (80..85), RPC level errors (100..106), message serialization
errors (120..124), IDL compiler errors (140..151), logger, thread pool,
socket and HTTP admin errors (160..214), synchronous HTTP
client errors (215..218). `to_string(ErrorCode)`
maps every code to its name; unknown codes render as `UNKNOWN_ERROR`.

### 4.3 Server and client status mapping

- On the server, `RpcServer::status_for(ErrorCode)` translates an internal
  error onto the wire `RpcStatus`: service/method/deadline/overload/
  cancelled map to their counterparts; invalid argument, malformed frame and
  limit exceeded map to `INVALID_REQUEST`; unsupported types and versions
  map to `NOT_SUPPORTED`; everything else maps to `INTERNAL_ERROR`.
- On the client, `RpcChannel::check_status(RpcStatus)` translates the wire
  status back to an `ErrorCode`. A timeout, malformed frame, truncated
  stream or peer close leaves the channel unusable, so the connection is
  dropped. Connecting belongs to the attempt rather than to the call, so the
  next attempt on that channel dials again: a call wrapped in a retry link
  recovers from a peer that hung up without the caller repeating it, and a
  call with no retry link reconnects on its next call.

### 4.4 The client's event loop

- Every client connection lives on one thread the client starts on its first use, and that
  thread, its driver, the connection it drives and the rule for giving that connection back are
  the endpoint's (`net/internal/client_endpoint.hpp`). `RpcChannel`, `HttpClient` and
  `Http2Client` all drive that one object, so the three of them reach the wire the same way: the
  loop builds the `IoDriver`, one `ClientDriver` over the client's `Resolver` and a
  `PeriodicTimer`, then runs that driver's reactor. Those are event-loop objects, so they are
  created inside the thread and destroyed there: the endpoint's destructor posts the destruction
  and joins, so no client destroys an object another thread is inside.
- The timer is the connection's only clock. A name still being resolved, an address still
  being dialed and a handshake still in progress all end at the deadline the attempt was
  given, which is what lets an unreachable peer cost the caller nothing but the frame it
  built.
- The channel's side is a four-state machine over the endpoint's connection -- `Idle`,
  `Connecting`, `Negotiating`, `Ready` -- and every transition happens on the loop. A frame
  handed over while the state is short of `Ready` is staged with the id its slot is registered
  under and written when the negotiation finishes; one whose call gave up in the meantime is
  skipped, because sending an id nobody expects an answer for is a protocol error. A
  connection that ends puts the machine back to `Idle`, so the next frame dials: that is
  what makes a retried attempt a fresh attempt instead of a write into a dead socket.
- The caller's thread only builds the frame, registers its slot and waits on the progress
  counter the loop bumps. `call_async` never dials, shakes a handshake or reads;
  `open_stream` waits for `Ready` because a stream's flow-control bit comes from the
  negotiation, and a channel with a compressor waits for the same reason -- a compressed
  frame's flag depends on that answer.
- A connection retired from one of its own callbacks is destroyed on the next turn of the
  loop rather than where the callback stands. That is the endpoint's rule, and every client
  above it inherits it rather than restating it: retiring closes the connection first, so its
  descriptor leaves the reactor before the object leaves the loop, because a handler that is
  destroyed while still registered stays a tag in `epoll` and the next readable event is
  dispatched to memory that no longer holds it. The reactor guards the other half of the same
  window: the array `epoll_wait()` returns is a snapshot, and a wakeup inside it runs the tasks
  -- including the one that destroys a retired connection -- so a tag whose handler is no longer
  registered is skipped rather than dispatched.

### 4.5 The HTTP client's endpoint

- `HttpClient` no longer owns a socket. Its connection, the name resolution before it and the
  dial that opens it all belong to a loop the client starts with its first request:
  `net/internal/client_endpoint.hpp` holds that loop, its one connection and the write backlog
  the caller hands over, and `net/internal/client_connection.hpp` is the connection itself.
  `request()` still returns the answer synchronously -- the caller asked for one -- but the
  waiting happens on a condition variable with a deadline instead of inside `poll()`.
- The endpoint is the same part every client needs, so it is written once. `Http2Client` drives
  its frames through the same object; a client that speaks one request at a time needs no slot
  table. `RpcChannel` drives it too, and what it adds above the endpoint is the slot table and the
  protocol stage over the transport -- request ids, the version offer, the answers -- not a second
  loop: it opens an attempt when a frame needs one (`start()` brings the loop up before the
  decision), reads through the endpoint's readable callback, and lets the endpoint give the
  connection back. The four-state machine stays the channel's because `Ready` is stricter than
  "the stream is up": it means the PING was answered.
- Bytes reach the socket through one of two doors, and which one a client uses says what it knows
  about them. `send()` takes whole units from the caller's thread, queues them and slices whatever
  the socket takes, which is the shape of a request with nothing riding on one write's answer --
  the two HTTP clients. `write()` runs on the loop and answers what the connection answered, which
  is what the channel needs: a frame belongs to a request id, and a backlog that refuses it has to
  end the attempt rather than queue the frame behind bytes the peer is not taking.
- The write backlog is the caller's bytes and the loop's writes. `send()` hands a whole request
  over and returns once the endpoint owns it; the connection writes what the socket takes and
  asks for more through `on_client_writable()` when it has room. A caller therefore never waits
  for the socket to accept the frame, and the bound on what is buffered stays the connection's
  (8 MiB), not a second limit invented here.
- The response is a state machine as well
  (`http/internal/response_reader.hpp`). The head, the framing decision, the length-delimited
  body, the chunked body with its trailers and the close-delimited body are one `advance()` that
  answers `NeedBytes` or `Done`; the readable callback appends and steps, and a close feeds the
  same machine one last time because a close is how a body without a length ends. The reader owns
  no socket, so any slicing of the same bytes must produce the same answer, and the cases in
  `tests/http_response_reader_test.cpp` say so byte by byte.
- The reader lives on the loop from the moment a request is installed, and dies there. The
  caller builds the request and the mailbox, then never touches the reader again: that is what
  lets a timeout close the endpoint while a readable callback is in the middle of a body, which
  is the one thing a shutdown path must not race.
- A connect that ended before the stream was up keeps the socket's own error, so the caller
  still learns `HTTP_CONNECTION_REFUSED` for a closed port and `ADDRESS_INVALID` for a host it
  cannot reach, rather than the flat `SOCKET_IO_ERROR` a completion callback alone would carry.
  `connect_timeout_ms` bounds the whole attempt, name resolution included -- the same reading
  curl gives `--connect-timeout` -- so a resolver that takes longer than the budget to answer
  "no such name" reports the timeout, not the answer it eventually found.
- An attempt is numbered. `open()` hands the loop a number, the loop stamps the number of the
  attempt it ends onto the failure it publishes, and the caller only reads that failure when the
  number is its own. Without the number, a reason left behind by the request before -- a close
  the caller itself asked for, a refused port already reported -- is indistinguishable from this
  one's, and the caller would return it without waiting for anything.
- `Http2Client` runs on the same endpoint, and its verbs are split the same way: a public call
  posts one task to the loop and waits on its own condition variable with that stream's budget,
  while the loop owns the frame parser, the window accounting and the writes. `StreamHandle`'s
  `send()` and `finish()` return once the bytes are scheduled rather than once they are on the
  wire -- what the windows will not take waits inside the stream for the grant that resumes it --
  which is the reading `HttpClient::send()` already had.
- A finished stream's record stays in the table until its caller collects the answer. The id is
  closed by the collection, not by the last frame: a peer that answers before a body has finished
  would otherwise have its answer erased under the write that is still looking for the stream, and
  the caller would be told its own opening was invalid.
- What ended a connection is recorded once and read by everyone. A verb that finds the wire gone
  answers with that reason rather than a bare `CONNECTION_CLOSED`, so an error the peer's own
  frames produced stays that error instead of a plain close; a stream that is simply not this
  client's -- one it never opened, or one it already collected -- is `INVALID_ARGUMENT` only while
  the connection is still up.
- The ALPN verdict belongs to the client, not to the endpoint. The endpoint reports the connection
  up with nothing written, which is the one moment both facts hold: a protocol was agreed, and not
  one application byte has left. `Http2Client` refuses there (`TLS_ALPN_MISMATCH`, before the
  preface), and a handshake that settled on nothing is refused the same way, because RFC 9113
  section 3.2 makes ALPN part of speaking h2 over `https`.
- What ends an exchange is the reader's verdict when it has one. A peer that closes mid-response
  is `HTTP_PARTIAL_RESPONSE` from the reader, and the close callback that follows does not
  overwrite it; a close the reader cannot conclude -- a broken transport, a handshake that never
  completed -- is `IO_ERROR`, which is what the same failure reported when this client read its
  own socket.

### 4.6 Version negotiation

- `PING` is the control frame that settles the protocol version before the
  first request. Its payload is exactly four bytes, `{min u16, max u16}` little
  endian, and both directions use that shape: the client offers the range it
  speaks, the server answers with its own.
- The version in use is the top of the overlap, derived on both sides from the
  two ranges, so neither has to trust a number the other picked. Disjoint ranges
  are answered `NOT_SUPPORTED` with the server's range still in the payload, so
  the caller can report what the server speaks.
- The framing byte stays `1` while the header layout is unchanged. The range
  carries one number today, `1..1`, because there is one protocol version: the
  metadata block (`HAS_METADATA`), multiplexing and cancellation all live in it.
  The range is still the thing a later revision widens to turn an optional
  payload feature on, which keeps an old peer usable at the version it knows
  instead of forking the header.
- A `PING` never enters the request path: it allocates no worker task, takes no
  in-flight slot, does not touch `inflight` and is not counted in
  `tinyrpc_rpc_requests_total` or the latency histograms.
- `RpcChannel` negotiates once per connection, immediately after connecting and
  before writing a request. A rejected or malformed answer closes the socket and
  surfaces as `UNSUPPORTED_VERSION`, so a version mismatch costs one round trip
  and never looks like a failed call.
- The server keeps the negotiated version per connection, on `Connection`: the
  answer to a PING is the only place it is written, and every later request frame
  on that socket is checked against it. A peer that promised version 1 and then
  sends the metadata block contradicts its own offer, so that frame is answered
  `INVALID_REQUEST` — and only that frame: the stream is still parseable, and the
  shape the peer did promise keeps being served. A connection that never sent a
  PING has declared nothing, so it is served either way; requiring a PING first
  would break every raw client that speaks one version only. PING stays
  unnegotiated on purpose: it is the frame that establishes the version, so it
  cannot be subject to it. The client needs no version state either, because the
  block belongs to the one version every peer speaks.
- The metadata block is where request scoped context lives, because the payload
  is the caller's: `deadline_unix_ms`, `trace_id` and `span_id` travel outside
  it, so a handler can act on them without the service schema knowing about
  them. A deadline is absolute unix epoch milliseconds, so a request that queued
  on the way is recognized as stale instead of getting a fresh budget.
- Deadline handling has two halves and both are now in place. A request whose
  deadline has already passed when the frame is read is answered
  `DEADLINE_EXCEEDED` without being dispatched: the caller stopped waiting, so
  running the handler would only take a slot from a live call. A request that
  expires *while* its async handler runs is answered by a wheel timer armed at
  dispatch, through the same reply-once gate as the handler — so a slow handler is
  cut off, its window slot returns, and the answer it eventually produces is
  dropped instead of being written twice. A synchronous handler cannot be
  interrupted: it owns the reactor thread, so it also owns the timer that would
  have to fire.
- The trace ids are carried, logged and forwarded. Every request scoped log line
  ends with ` trace=<32 hex> span=<16 hex>` when the peer sent either
  (`codec::trace_log_fields`), and an async handler hands its context downstream
  by passing `codec::child_metadata(context.metadata(), new_span_id)` to
  `RpcChannel::set_trace_context` — same trace, new span, no schema involvement.

### 4.7 Sampling and export

- An attached exporter is the switch. With none set, a request produces no span,
  reads no extra clock and does no id work: the ids keep being logged and
  forwarded exactly as before. This is deliberate — a framework that cannot be
  turned off costs every deployment for a feature most of them do not run.
- A request becomes a `trace::Span` before routing, so a refused request still
  produces one: `SERVICE_NOT_FOUND` and `DEADLINE_EXCEEDED` spans are half the
  reason to collect them. Sync and async requests share the path; an async one
  keeps its span in the request state and exports when the call settles, which
  happens exactly once because every exit shares one settlement — the handler, the
  deadline timer, a cancel, a peer close and a shutdown retirement cannot each
  produce a record.
- One hop is two spans joined by a parent link, not one id shared by both ends: a
  served request mints its own span id and records the caller's as its parent,
  which is the shape a collector draws and what `parentSpanId` in the OTLP encoding
  names. A call that never crossed a socket -- the gRPC bridge handing a request to
  the server in process -- starts and ends its span in that entry, so both
  transports produce the same pair of spans for the same hop.
- A hop that started somewhere else joins through W3C `traceparent`
  (`trace/w3c.hpp`): the pair is read out of the HTTP/2 header block or written
  onto an outbound request from the context the calling thread is inside. The
  native frame keeps its binary ids, so a peer that speaks only those is unaffected,
  and a process that speaks both describes one trace either way.
- Sampling is a function of the trace id alone (`trace::Sampler`), never of
  arrival order or of a per process counter: every hop sees the same id, so a
  deterministic sampler makes a whole trace sampled or dropped without a sampling
  flag on the wire. `RatioSampler` hashes the 16 bytes into
  `TRACE_SAMPLE_BUCKET_COUNT` buckets and keeps a configurable share of them, so
  the rate is a property of the deployment rather than of the request. An empty
  sampler means keep everything.
- A request that arrives without ids gets minted ones, written back into the
  metadata the handler sees. Without that, a caller that never set a context
  could be traced on the server but not across it: the handler's downstream call
  would start a new trace from nothing. The ids are minted whether or not the
  sampler keeps the span, because the next hop's verdict is derived from them.
- `trace::Exporter::export_span` runs on the reactor thread that finished the
  request, after the answer is queued, so a sink that blocks would stall every
  connection on that reactor. The interface says so and `LineExporter` is the
  only implementation here: one text line per span, threaded through the pipeline
  and written through a mutex because reactors share the stream. A sink that pays a
  fixed cost per delivery — an HTTP POST, an fsync — overrides `export_batch` and is
  driven by `BatchExporter` instead.
- `trace::BatchExporter` decorates a sink and is the arrangement that makes a slow
  one safe: `export_span` appends to a queue and returns, and one thread drains up to
  `TRACE_BATCH_MAX_SPANS` records per `export_batch` call. The queue is drained when
  it fills, on `flush()`, on destruction, and otherwise every
  `TRACE_BATCH_FLUSH_INTERVAL_MS` — the interval is what bounds the age of a trace in
  an idle process, where a batch would never fill.
- The queue is bounded at `TRACE_BATCH_QUEUE_MAX_SPANS` and a full one drops the
  span and counts it, because tracing is diagnostics: losing samples is the right
  trade against stalling the requests that produce them, and the counter is the
  signal that the sink cannot keep up. Blocking a reactor to deliver a span would
  turn a slow collector into a stalled server. Drain-on-destruction exists for the
  opposite reason: the spans accepted just before shutdown are usually the interesting
  ones.
- `trace::OtlpHttpExporter` is the network sink: it encodes a batch as an OTLP/JSON
  `ExportTraceServiceRequest` and POSTs it to `/v1/traces` through the synchronous
  `http::HttpClient`, which is why it belongs behind `BatchExporter` and nowhere
  else — its request blocks for the duration of a round trip. The encoder is a free
  function (`encode_otlp_json`) instead of a protobuf dependency: four levels of
  nesting and a handful of fields, following the OTLP JSON mapping's rules (camelCase
  names, ids as lowercase hex, int64 timestamps as strings, `kind` 2/3 for
  server/client, `status.code` 1/2 for ok/error) because a collector parses the same
  protobuf message from it.
- A failed delivery is counted, never retried: `failed_batch_count()` and
  `last_status()` separate "collector rejected us" from "collector was not there", and
  the queue above already bounds the backlog. Retrying inside the sink would only add
  a second, unbounded retry policy on top of a bounded queue.
- The client records its half. `RpcChannel::set_trace_pipeline` attaches a sampler
  and an exporter to the channel, `call()` wraps the whole call — connection,
  negotiation, send, wait — in one span, and the export happens on the calling
  thread, not on a reactor, so a sink here may block. A failed call is a span too:
  the outcome is mapped through the same `codec::to_rpc_status` the server uses, so
  both sides of one hop cannot disagree about what happened.
- A traced channel mints the ids when the caller set no context, and sends them, so
  the server span lands under the same trace without every call site inventing one.
  An untraced channel mints nothing and puts nothing new on the wire. Both sides
  record one hop under one span id and are told apart by `SpanKind` (`client` /
  `server`): the ids say where the call was, not that there are two nested spans.
- `RpcClient` records one span per attempt, and that is the unit the governance
  chain works in: a call the bucket, the balancer or the breaker refuses never
  reaches a channel, so without a facade level span it would be missing from the
  trace while the metrics counted it. The span therefore carries the outcome of the
  whole chain, plus the node it settled on in `peer`, which is what makes an
  isolation readable — a client span that cannot name the backend cannot explain a
  `CIRCUIT_OPEN`. The pooled channels get no pipeline of their own, or every call
  would be recorded twice.
- Each attempt mints a fresh span id under the trace, so a caller that retries a
  failed call shows up as several attempts instead of one span that hides where the
  time went. Because of that the facade's context carries a trace id only: a span id
  set by the caller would make a retry indistinguishable from the attempt it
  retried. The facade stamps the ids it recorded with onto the leased channel, which
  means a pooled channel has to be told when an attempt is *not* traced: it clears
  the context instead of inheriting the ids of its previous call.

### 4.8 Configuring the pipeline

- `trace::parse_trace_options` reads one `[trace]` section into `TraceOptions`, and
  `trace::make_trace_pipeline` turns those options into the pair the server and the
  client consume. The split exists because the two halves answer different questions:
  parsing is about what an operator wrote, building is about which sampler and which
  sink those words add up to, and a program that assembles options in code skips the
  first without losing the checks of the second.
- The section is optional and off by default. A missing `[trace]` is a disabled
  pipeline, not an error: every deployment starts untraced, so making the section
  mandatory would only teach people to write one they never read.
- Disabled means both halves are null, and that is the whole cost model: the server
  tests the exporter once per request (`RpcServer::Options::exporter`), the channel
  and the facade do the same, so with tracing off no id is minted for a span, no span
  is started and no clock is read beyond what the request already needed. A
  `NeverSampleSampler` would not give that — it is a verdict taken per request, and a
  verdict is work.
- Values are validated whether or not the switch is on. A ratio outside `[0, 1]`, a
  path that is not absolute, a queue smaller than one batch or a port that is not a
  port are refused at startup; discovering them on the day someone enables tracing
  would mean the mistake sat in the file for months. The only check that follows the
  switch is the presence of `endpoint`, because that is the one thing an untraced
  deployment may legitimately leave out.
- Everything the section describes is a `TraceOptions` field, and the defaults there
  are the documented ones. That is why the config surface is not a second, parallel
  description of the pipeline: the ini keys are a spelling of the struct, and the
  struct is what the code reads.
- One pipeline serves both ends of a process. The sampler is a function of the trace
  id and the sink does not care which side produced a record — `SpanKind` says so —
  so a program that both serves and calls attaches the same `sampler()` / `exporter()`
  pair twice, and both halves share one queue, one flush and one pair of counters.
- `make_trace_pipeline` takes an optional sink, and only a test passes one. It is
  still wrapped in `BatchExporter`, so a configured pipeline exercised with a
  `LineExporter` batches, counts and drains exactly like the deployment's OTLP one;
  without the seam the only way to test the wiring would be to run a collector.

## 5. Backpressure and upper bounds

### 5.1 Per-connection bounds

- Read path: the incremental read buffer is closed at
  `RPC_FRAME_MAX_TOTAL_SIZE * 2` (16 MiB). A connection that pushes past
  this bound is closed instead of buffering an unbounded half-stream.
- Write path: the write backlog is capped at
  `CONNECTION_MAX_WRITE_BACKLOG_SIZE = 8 MiB`. When a frame would exceed the
  cap, the backlog is rolled back to its pre-frame size and the send fails
  with `RESOURCE_EXHAUSTED`.
- Writes are attempted inline; only when the socket buffer is full does the
  connection switch to `EPOLLOUT` interest and wait for writability.

### 5.2 Connection and queue caps

- Server connections are capped at `SERVER_MAX_CONNECTION_COUNT = 65536`.
  Peers accepted beyond the cap are rejected immediately and counted in
  `rejected_count()`; the listener keeps running.
- The HTTP admin server applies the same connection cap.
- The business thread pool queue holds at most
  `THREAD_POOL_MAX_PENDING_TASK_COUNT = 65536` pending tasks; a full queue
  rejects the task fast with `RESOURCE_EXHAUSTED`.
- One connection may have at most
  `SERVER_MAX_INFLIGHT_PER_CONNECTION = 64` requests inside an async handler.
  At the cap the connection stops reading (`EPOLLIN` cleared, edge detection
  re-armed when reading resumes) and the rest of the burst waits in the read
  buffer, so a single peer is pushed back by TCP instead of queueing unbounded
  work; an answer reopens the window and drains the buffered frames. Sync
  handlers never occupy a slot.
- The logger queue holds `LOG_RING_BUFFER_CAPACITY = 8192` records. When it
  is full the producer blocks briefly (bounded by `LOG_FLUSH_INTERVAL_MS`)
  waiting for space; write failures are counted in `dropped_count()`.

### 5.3 Idle reclamation

- Each server connection carries an idle deadline, default
  `SERVER_CONNECTION_IDLE_TIMEOUT_SECONDS = 120` seconds, advanced by the
  connection manager's wheel. The deadline is lazy: a connection that was
  active when its deadline fired is rescheduled for the remaining time
  instead of being evicted.
- A periodic wheel timer (interval `CONNECTION_IDLE_SWEEP_INTERVAL_MS =
  1000` ms) reaps peers that closed themselves.
- Client-side pooled channels expire lazily on acquire: a channel idle
  longer than `idle_timeout_ms` (default `CLIENT_CONNECTION_IDLE_TIMEOUT_MS =
  5000`, below both deadlines above) is closed instead of parked. A parked
  socket is also proved alive before it is lent -- readiness with no timeout,
  then `MSG_PEEK` of one byte, where an empty answer is the peer's close --
  because this side learns nothing about a dead peer until something touches
  the socket, and by then the call that borrowed it has spent a round trip.
