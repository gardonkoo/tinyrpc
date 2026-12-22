# Implemented surface

What ships today, kept out of the README so the front door stays short.
Gaps that still need work are tracked as individual issues rather than
being listed here.

## Implemented surface

- Build system with all project options (tests, benchmark, fuzz, idlc,
  ASAN/TSAN, Werror, debug symbols, log disable).
- `ErrorCode`, `Expected<T, ErrorCode>`, `BufferView`, `Buffer`, `FdGuard`.
- Codec primitives: little endian load/store, ZigZag, Varint with bounded
  decoding, length prefixed strings, RPC frame encode/decode with hard size
  limits, and streaming frames (`STREAM_START` / `STREAM_MESSAGE` /
  `STREAM_END`) whose shape is checked per type.
- Message codec (`include/tinyrpc/idl`): descriptor driven encoding and decoding
  for `bool`, `int32`, `int64`, `uint32`, `uint64`, `sint32`, `sint64`,
  `fixed32`, `fixed64`, `sfixed32`, `sfixed64`, `float`, `double`, `string`,
  `bytes`, `enum` and nested messages; `optional` / `required` / `repeated`
  labels; packed and unpacked repeated fields; `map<K,V>` entries (repeated
  entry messages, key deduplication with last-wins) and `oneof` mutual
  exclusion; unknown field skipping; limits on nesting depth, repeated element
  count, map entry count and string size.
- IDL parser (`include/tinyrpc/idl/parser.hpp`, `include/tinyrpc/idl/loader.hpp`):
  hand written lexer and recursive descent parser for `package` / `message` /
  `enum` / `service`, `map<K, V>` fields and `oneof` blocks, `//` and `/* */`
  comments, `[packed = true]` field options, `stream` request and response
  markers on service methods, `reserved` field numbers, spans and names, and
  `import "file.idl"` resolved relative to the importing document; two phase
  descriptor construction with duplicate, unknown type, invalid map key type,
  field number and reserved tag validation; failures surface as `IDL_*` error
  codes and clear the schema.
- Async logger (`include/tinyrpc/log/logger.hpp`): bounded multi-producer
  lock-free queue with per-slot sequence numbers, one writer thread draining
  batches, producer-side formatting (`YYYY-MM-DD HH:MM:SS.mmm [LEVEL] tid=...
  file:line message`), atomic hot-swappable level, file sink with size based
  rotation or stderr, blocking back pressure when the queue is full, `flush()`
  barrier, and a synchronous fallback outside the running window.
  `TINYRPC_LOG_DISABLE` compiles every macro to a no-op.
- Reusable bounded MPSC queue (`include/tinyrpc/util/internal/mpsc_queue.hpp`): per-slot
  sequence numbers, CAS producers, single consumer, capacity rounded up to a
  power of two, shared by the logger and the thread pool.
- Thread pool (`include/tinyrpc/concurrency/thread_pool.hpp`): fixed worker
  floor, soft growth under backlog, hard worker cap, full-queue fast failure
  with `RESOURCE_EXHAUSTED`, idle timeout reclamation, drained `stop()`, and
  metrics for pending, completed, rejected and failed tasks. Exceptions are
  contained per task.
- Memory pool (`include/tinyrpc/memory/memory_pool.hpp`): fixed 4 KiB blocks in
  published groups, lock-free tagged Treiber free list, magic marker per block
  that rejects double releases with `MEMORY_POOL_INVALID_BLOCK`, preallocation
  plus on-demand growth up to a global block cap, and `MemoryBlock` RAII handles
  that return the block on scope exit.
- Reactor (`include/tinyrpc/net/internal/epoll_reactor.hpp`,
  `include/tinyrpc/net/internal/kqueue_reactor.hpp`): edge triggered `epoll_wait()` /
  `kevent()` loops, `eventfd` or self-pipe wakeup for `stop()`, native periodic
  timers (`timerfd` / `EVFILT_TIMER`), handler registration, callbacks that return
  `false` to unregister, and error and hangup routing. Socket helpers cover listener
  setup, `accept_socket()`, bounded connect and `read_available()` draining.
- Connection layer (`include/tinyrpc/net/connection.hpp`,
  `connection_manager.hpp`): incremental frame decoding per connection, bounded
  read and write buffers, inline writes with `EPOLLOUT` fallback, protocol errors
  closing the stream, connection cap, timer wheel driven per-connection idle
  deadlines and closed-peer reaping, and atomic accepted / rejected / idle-closed
  counters. Lifecycle events are logged.
- Transport seam and TLS (`include/tinyrpc/net/transport.hpp`,
  `include/tinyrpc/net/tls`): `Connection` reads and writes through one
  `Transport`, so a plain socket and a TLS session differ only in the factory;
  `TINYRPC_ENABLE_TLS` (on by default; OFF links neither library) builds both the
  OpenSSL and mbedTLS adapters through `net/tls/internal/provider_abi.h` and selects
  one at runtime with the `provider` key of the startup INI's `[tls]` section;
  `verify_peer`,
  `require_client_certificate` and `peer_identity()` are available, and
  `tls::make_transport_factory` serves the RPC channel, the RPC server, the HTTP
  client and the admin plane. No header outside `net/tls/` names either library.
- Timing wheel (`include/tinyrpc/timer/timer_wheel.hpp`): hashed wheel with an
  explicit millisecond clock, carry-over for delays spanning multiple rounds,
  full-round scan on large clock jumps, cancellation, callback driven
  rescheduling, and scheduled / fired / cancelled counters. The connection
  manager uses it for idle deadlines and periodic reaping; `clear()` drops all
  pending timers on shutdown.
- INI configuration (`include/tinyrpc/config/ini.hpp`): bounded parser for
  sections and key/value pairs, typed `get_int` / `get_double` / `get_bool`
  accessors, tolerant
  comment, blank line, CRLF and whitespace handling, plus hard limits on file
  size, line length, section count and keys per section.
- Restricted JSON (`include/tinyrpc/config/json.hpp`): hand-written recursive
  descent parser for the admin configuration subset, full string escape and
  surrogate pair handling, bounded document size, depth, string length, array
  and object sizes, and typed accessors that report `CONFIG_TYPE_MISMATCH`.
- Client load balancing (`include/tinyrpc/governance/load_balancer.hpp`):
  backend nodes with consecutive-failure isolation and timed recovery probes,
  `NO_AVAILABLE_BACKEND` when nothing is healthy, and round robin, random and
  smooth weighted round robin strategies under a node count cap.
- Circuit breaker (`include/tinyrpc/governance/circuit_breaker.hpp`): closed /
  open / half-open state machine with a single half-open probe, compare-exchange
  transitions, configurable failure threshold and open window, and rejection /
  open / close counters.
- Rate limiting (`include/tinyrpc/governance/rate_limiter.hpp`): token bucket
  that starts full, refills from an explicit millisecond clock, clamps at the
  burst capacity, supports fractional costs and counts rejections.
- `idlc` code generator (`include/tinyrpc/idl/internal/generator.hpp`, `tools/idlc`):
  emits typed structs and `enum class` declarations, including `std::map`
  containers for map fields and `std::optional` members for oneof groups;
  resolves message nesting in dependency order, generates `to_message` /
  `from_message` / `encode` / `decode` helpers over the dynamic message API, and
  splits services into a client stub header (`<Service>Client` over an injected
  call callback) and a server header (`<Service>` interface plus
  `<Service>Dispatcher`).
- Unary RPC (`include/tinyrpc/rpc/rpc_server.hpp`,
  `rpc_channel.hpp`): service registry with duplicate and limit checks, frame
  dispatch with `RpcStatus` mapping and request id echo, request / failure /
  connection counters, plus a synchronous client channel with connect, request
  and response deadlines, status translation and reconnect on failure.
- Streaming RPC (`include/tinyrpc/rpc/rpc_server.hpp`,
  `rpc_channel.hpp`): `register_stream_service` on the server and
  `open_stream` on the channel, a `ServerStream` / `Stream` handle on each side
  with blocking `recv`, `send`, `finish`, `fail` and `cancel`, half close in
  either direction, per connection and per stream byte caps, a bounded receive
  queue, a deadline timer, and cancellation that wakes a handler parked in
  `recv`. `register_mixed_service` hosts a service that both answers and
  streams, so one service name keeps one entry; the generated stubs bind it
  through `register_with`, and `RpcClient::open_stream` opens one on the facade
  path, so a stream takes a rate limiter token once, selects a node through the
  balancer, holds a pool lease for its lifetime, and reports its outcome back to
  the breaker and balancer when it closes. Streams run the same interceptor
  chain as calls, so authentication, authorization and the audit trail cover
  them too, and they export a span with `messages_in` / `messages_out` counts
  plus `tinyrpc_rpc_active_streams`, `tinyrpc_rpc_stream_seconds` and
  `tinyrpc_rpc_stream_messages_total`.
- Server-side interceptor chain (`include/tinyrpc/rpc/interceptor.hpp`,
  `authorization.hpp`, `identity_limit.hpp`, `include/tinyrpc/audit`):
  authentication against a credential table, method-scoped authorization, a
  per-identity quota, per-method rate limiting and a call audit record, each a
  link that runs in the order it was added and may answer instead of calling
  next. Streams run the same chain, so a stream is authenticated, authorized and
  audited exactly as a call is.
- Handler dispatch pools (`include/tinyrpc/rpc/rpc_server.hpp`): async handlers
  run on a pool of exactly `worker_count` threads; a service named in
  `service_workers` gets a pool of its own, so one slow service cannot crowd the
  others; a full queue answers `OVERLOADED` instead of growing the thread count
  behind the operator's back; a per-connection in-flight window turns a burst
  into TCP backpressure; and a request that expires while it waits or runs is
  answered `DEADLINE_EXCEEDED`, with the answer its handler eventually produces
  dropped.
- Multi reactor server (`include/tinyrpc/rpc/rpc_server.hpp`): the server can own
  a reactor pool, accepts on one listener and hands each connection to the next
  reactor round-robin, runs one `run()` thread per reactor, shares one immutable
  service table behind an atomic pointer and exposes per endpoint accept
  counters.
- Client connection pool (`include/tinyrpc/rpc/connection_pool.hpp`): per node  channel pool with a hard connection cap, move-only RAII leases that return the
  channel on scope exit, reuse of connected channels, lazy idle expiry and
  immediate retirement of disconnected channels, plus created / dropped / live /
  idle counters.
- Metrics and HTTP admin service (`include/tinyrpc/metrics`,
  `include/tinyrpc/http`): counter / gauge / histogram registry with labels and
  Prometheus rendering, an OTLP/JSON metrics encoder and a scheduled pusher
  (`otlp_pusher.hpp`) for processes a scrape cannot reach, bounded HTTP/1.x
  request parsing and serialization, a
  reactor served admin endpoint with `/health`, `/ready`, `/metrics`,
  `GET`/`POST` `/admin/config`, `GET` `/admin/status`, `POST` `/admin/drain` and
  `GET` `/admin/audit`, allowlist and range validation with read only keys,
  version bumped snapshots and a change callback, an identity table with
  viewer / operator / admin roles, per identity token sets that can be rotated at
  runtime through `set_identities` with a per-token id and validity window
  (`not_before`/`expires_at`), a single `auth_token` shorthand for the
  one-secret deployment plus a
  loopback-only default for the admin plane, a source-keyed throttle that answers
  `429` with `Retry-After` once a guesser's budget is spent, a CSRF guard that
  refuses a mutation shaped like a page, an audit record per mutating route
  naming the identity, the token id, the peer and the config version
  into a `RingLog` (paged by `/admin/audit`, redirectable through
  `set_audit_sink` to a durable `AsyncFileSink` with a `Durability` policy), an
  optional TLS context for that
  plane (a remote bind needs either TLS or an explicit plaintext opt-in), a
  `/ready` probe that turns `503` as soon as `drain()` begins, and
  `RpcServer::set_metrics` / `publish_metrics` wiring request, failure, status,
  latency, connection, reactor and service metrics into the registry, labeled by
  listening endpoint.
- Synchronous HTTP client (`include/tinyrpc/http/http_client.hpp`): blocking
  client with separate connect / write / read deadlines and the full method surface
  (`get/head/post/put/patch/del/options` plus `request(method_token, ...)`, including
  `OPTIONS *`), `Content-Length`/`Content-Type` written once with caller headers held
  to the token/field-value grammar, configurable `HttpLimits`, response parsing into
  `HttpResponseMessage`, `Content-Length` and chunked response framing (trailer
  discarded, unknown transfer codings refused, an unframed response refused rather than
  read as empty), redirect following (301/302 POST->GET, 303->GET, 307/308 replayed,
  bounded hops, cross-authority refused), keep-alive reuse with
  `reused_request_count()`, hostname resolution through the shared `Resolver` with every
  dialable address tried in order, and an optional TLS context that wraps the socket
  without changing any HTTP code above it; `101` upgrades stay refused with
  `HTTP_PROTOCOL_UNSUPPORTED`.
- Service discovery (`include/tinyrpc/registry/registry.hpp`): `FileRegistry`
  reloads a JSON / INI node table on mtime movement, `DnsRegistry` expands a
  name into its addresses (`name#0..#n`), inherits weights, skips names that
  resolve to nothing while counting them, re-resolves every `REGISTRY_DNS_POLL_MS`
  off its own thread through `AsyncResolver` (`include/tinyrpc/net/async_resolver.hpp`),
  and keeps the last answer of a name that has not answered for up to
  `REGISTRY_DNS_MAX_MISSED_POLLS` polls; both publish `RegistryDelta` (added /
  removed / weight-only changed) to `watch()` subscribers through a move-only
  `Subscription`, and the shared `diff_specs` gives both registries the same
  "the table moved" semantics.
- HTTP server keep-alive (`include/tinyrpc/http/http_server.hpp`): one TCP
  connection serves several requests under HTTP/1.x negotiation semantics;
  an idle reused connection is reaped by a `TimerWheel` deadline, each
  connection is capped at `HTTP_KEEP_ALIVE_MAX_REQUESTS_PER_CONNECTION`
  requests, and `Options::keep_alive_enabled = false` restores the legacy
  one-shot mode.
- Trace pipeline (`include/tinyrpc/trace`): one span per request on the server and
  on the channel, one per attempt at the client facade, a `Sampler` whose verdict
  is a hash of the trace id so every hop of a trace agrees without a flag on the
  wire, `LineExporter` and an OTLP/HTTP exporter that encodes an
  `ExportTraceServiceRequest` as JSON by hand, and a `BatchExporter` that moves
  delivery to its own thread with a bounded queue that drops and counts instead of
  blocking a reactor.
- Trace configuration (`include/tinyrpc/trace/config.hpp`): the `[trace]` INI
  section parsed into `TraceOptions` with a range check per key, and
  `make_trace_pipeline` assembling sampler, batcher and OTLP sink from it. A
  document without the section is a disabled pipeline whose accessors are null,
  which is what keeps an untraced deployment at its old request-path cost.
- HTTP/2 gRPC interop (`include/tinyrpc/http2`): an h2c endpoint that answers
  unary gRPC calls, so `grpcurl`, Envoy and the language SDKs can reach a
  service the native protocol does not cover. A complete frame layer
  (`frame.hpp`), RFC 7541 header compression with the full decoder -- all four
  representations, the dynamic table with eviction, Huffman strings -- and a
  conservative encoder (`hpack.hpp`), the length prefix and the sixteen statuses
  with their `ErrorCode` mapping (`grpc.hpp`), and the server itself
  (`server.hpp`): preface detection, SETTINGS with ack, PING, WINDOW_UPDATE,
  RST_STREAM, GOAWAY, HEADERS plus CONTINUATION reassembly, Trailers-Only
  replies for a call refused before it produces a message, `415` for a request
  that is not gRPC, and flow control in both directions so a body or a reply
  larger than the initial 64 KiB window still moves.
- Unit tests (1037 cases across four binaries: 1009 in `tinyrpc_tests`, 9 in the
  echo idlc generated target, 14 in the map/oneof features generated target and
  5 in the streaming stubs generated target) including end to end
  idlc tests that generate message,
  client and server headers from `tests/data/echo.idl` and
  `tests/data/map_oneof.idl` at build time, round trips
  a typed request through the generated client, dispatcher and service, a
  loopback echo round trip through the reactor, framed request/response round
  trips through the connection manager, a typed client stub calling a typed
  dispatcher over real frames, INI parsing against `examples/server.ini`,
  JSON parsing with limit and unicode coverage, load balancer health and
  weighting checks, circuit breaker state transitions, token bucket refill
  behavior, plus codec benchmarks, an end to end unary RPC benchmark (payload
  scaling, pooled channels, 1 to 8 concurrent clients) and five fuzz entry
  points (varint, frame, message, IDL parser, HTTP request parser).
