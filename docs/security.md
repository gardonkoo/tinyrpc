# Security posture and known gaps

This document lists the boundary checkpoints, enforced upper bounds, DoS
attack surface and existing mitigations for the base revision
(`feature/core-idl-pipeline` @ 3e25418). Only mechanisms actually implemented
in `include/tinyrpc/` are described as mitigations. Unimplemented or
partial protections are collected in section 6, explicitly marked as
**known gap**.

## 1. Scope

The framework covers a unary RPC over TCP, a bounded HTTP/1.x admin
endpoint, the INI/JSON config parsers, the descriptor-driven message codec
and the process-side governance components (circuit breaker, token bucket,
load balancer). It does not provide TLS, authentication, authorization or
a sandbox for decoded payloads.

## 2. Boundary checkpoints

### 2.1 RPC protocol decode

Decode happens in three staged checkpoints, before any body allocation:

1. **Header checkpoint** (`codec/frame.hpp::decode_frame_header`): the 20
   byte header is validated on its own. Magic, version, message type,
   reserved flag bits, wire status, reserved field and `frame_size` are
   checked before the frame body is touched.
2. **Body checkpoint** (`decode_frame`): stream/ping types and the
   `END_STREAM` flag are rejected; service and method name lengths are
   checked against 128 bytes; payload size is checked against the payload
   cap.
3. **Connection checkpoint** (`net/connection.hpp`): a malformed header,
   an oversized announced frame or a recv error closes the connection instead
   of desynchronizing the stream. The read buffer is closed at
   `RPC_FRAME_MAX_TOTAL_SIZE * 2`; the write backlog is capped at
   `CONNECTION_MAX_WRITE_BACKLOG_SIZE`.

### 2.2 HTTP admin request parse

`http/http_message.hpp` and `http/http_server.hpp` enforce:

- Request line length, header block size and header field count before a
  route is dispatched.
- Body size limit after headers are parsed.
- Only `GET` and `POST` are routed; any other method answers `405`.
- Connection reuse is negotiated per request: HTTP/1.1 keeps the connection
  alive by default and HTTP/1.0 closes by default; an explicit
  `Connection: close` / `Connection: keep-alive` overrides the default. The
  response `Connection` header matches the actual behaviour.
- An idle reused connection is closed by a `TimerWheel` deadline; a reused
  connection also stops after
  `HTTP_KEEP_ALIVE_MAX_REQUESTS_PER_CONNECTION` requests.
- Undeclared paths answer `404`.

### 2.3 Config parsers

- **INI** (`config/ini.hpp`): file size, line length, section count, keys
  per section, key length and value length are bounded before storage.
- **JSON** (`config/json.hpp`): document size, recursion depth, string
  length, array element count and object member count are bounded; trailing
  bytes, comments, trailing commas and non-standard numbers are rejected.

### 2.4 Message codec

`idl/binary_codec.hpp` enforces field number, nesting depth, repeated
element count and string/bytes length limits during encode and decode.

## 3. Enforced upper bounds

### 3.1 Protocol and connection

| Bound | Value | Constant |
| --- | --- | --- |
| Maximum total frame size | 8 MiB | `RPC_FRAME_MAX_TOTAL_SIZE` |
| Maximum payload size | 8 MiB − 20 bytes | `RPC_FRAME_MAX_PAYLOAD_SIZE` |
| Service / method name length | 128 bytes each | `RPC_MAX_SERVICE_NAME_LENGTH` / `RPC_MAX_METHOD_NAME_LENGTH` |
| Read buffer close threshold | 16 MiB (2 × max frame) | `RPC_FRAME_MAX_TOTAL_SIZE * 2` |
| Write backlog cap | 8 MiB | `CONNECTION_MAX_WRITE_BACKLOG_SIZE` |
| Server connection cap | 65536 | `SERVER_MAX_CONNECTION_COUNT` |
| Server idle timeout | 120 s | `SERVER_CONNECTION_IDLE_TIMEOUT_SECONDS` |
| Idle sweep interval | 1000 ms | `CONNECTION_IDLE_SWEEP_INTERVAL_MS` |
| Reactor event batch | 256 | `REACTOR_MAX_EVENT_COUNT` |
| Reactor poll timeout | 100 ms | `REACTOR_POLL_TIMEOUT_MS` |

### 3.2 HTTP admin

| Bound | Value | Constant |
| --- | --- | --- |
| Request line length | 1 KiB | `HTTP_MAX_REQUEST_LINE_LENGTH` |
| Header block size | 8 KiB | `HTTP_MAX_HEADER_SIZE` |
| Header field count | 64 | `HTTP_MAX_HEADER_COUNT` |
| Body size | 64 KiB | `HTTP_MAX_BODY_SIZE` |
| Response size | 256 KiB | `HTTP_MAX_RESPONSE_SIZE` |
| Keep-alive idle timeout | 10 s | `HTTP_KEEP_ALIVE_TIMEOUT_SECONDS` |
| Max requests per reused connection | 1000 | `HTTP_KEEP_ALIVE_MAX_REQUESTS_PER_CONNECTION` |

HTTP error mapping: `405` for unsupported methods, `413` for body above
64 KiB, `431` for header block above 8 KiB or more than 64 headers, `400`
for other malformed requests, `401` for a missing or wrong bearer token on a
guarded route, `404` for unknown paths.

### 3.3 Config input

| Bound | Value | Constant |
| --- | --- | --- |
| INI file size | 256 KiB | `INI_MAX_FILE_SIZE` |
| INI line length | 1024 bytes | `INI_MAX_LINE_LENGTH` |
| INI section count | 64 | `INI_MAX_SECTION_COUNT` |
| INI keys per section | 128 | `INI_MAX_KEY_COUNT_PER_SECTION` |
| INI key length | 64 bytes | `INI_MAX_KEY_LENGTH` |
| INI value length | 512 bytes | `INI_MAX_VALUE_LENGTH` |
| JSON document size | 64 KiB | `JSON_MAX_DOCUMENT_SIZE` |
| JSON recursion depth | 16 | `JSON_MAX_RECURSION_DEPTH` |
| JSON string length | 4096 bytes | `JSON_MAX_STRING_LENGTH` |
| JSON array elements | 256 | `JSON_MAX_ARRAY_ELEMENTS` |
| JSON object members | 256 | `JSON_MAX_OBJECT_MEMBERS` |

### 3.4 Message and runtime components

| Bound | Value | Constant |
| --- | --- | --- |
| Message field number | `(1 << 29) - 1` | `MESSAGE_MAX_FIELD_NUMBER` |
| Message nesting depth | 16 | `MESSAGE_MAX_NESTING_DEPTH` |
| Repeated elements | 65536 | `MESSAGE_MAX_REPEATED_ELEMENTS` |
| String/bytes length | 1 MiB | `MESSAGE_MAX_STRING_BYTES` |
| Logger queue capacity | 8192 records | `LOG_RING_BUFFER_CAPACITY` |
| Logger message length | 1024 bytes | `LOG_MAX_MESSAGE_LENGTH` |
| Logger batch flush | 256 records | `LOG_BATCH_FLUSH_COUNT` |
| Logger file max size | 64 MiB | `LOG_MAX_FILE_SIZE` |
| Timer wheel slots | 512 | `TIMER_WHEEL_SLOT_COUNT` |
| Timer wheel tick | 100 ms | `TIMER_WHEEL_TICK_MS` |
| Thread pool pending tasks | 65536 | `THREAD_POOL_MAX_PENDING_TASK_COUNT` |
| Thread pool workers | 2..64 | `THREAD_POOL_MIN_WORKER_COUNT` / `THREAD_POOL_MAX_WORKER_COUNT` |
| Memory block size | 4 KiB | `MEMORY_POOL_BLOCK_SIZE` |
| Memory block cap | 65536 | `MEMORY_POOL_MAX_BLOCK_COUNT` |

## 4. DoS attack surface and existing mitigations

### 4.1 Half-packet / slow header

- **Surface**: a peer sends part of a frame header and stalls, holding a
  connection open.
- **Mitigation**: reads are incremental and the header is decoded as a
  resynchronization point; incomplete tails stay buffered. Each server
  connection carries an idle deadline (120 s by default) enforced by the
  connection manager's timing wheel; an idle peer is reaped. The client
  channel waits on `poll()` bounded by its per-call deadline, so a dead
  peer turns into `CONNECTION_TIMEOUT` rather than a hung thread.

### 4.2 Oversized announced frame

- **Surface**: a peer announces a huge `frame_size` to force large
  allocations.
- **Mitigation**: `frame_size` is checked against the 8 MiB cap in the
  header checkpoint; an oversized announcement closes the connection. The
  read buffer itself is closed at 16 MiB, and the body length prefixes are
  checked against their caps before bytes are consumed.

### 4.3 Slow connection (slowloris-style)

- **Surface**: a peer trickles bytes to keep the connection alive.
- **Mitigation**: server idle deadlines reap inactive connections. The HTTP
  admin server may reuse a connection across several requests, so one peer can
  hold a connection longer than a single response; reuse is still bounded: an
  idle reused connection is closed after `HTTP_KEEP_ALIVE_TIMEOUT_SECONDS` (10
  s, configurable through `HttpServer::Options` / its setters), and a
  connection serves at most `HTTP_KEEP_ALIVE_MAX_REQUESTS_PER_CONNECTION`
  (1000) requests before the response carries `Connection: close` and the
  socket shuts down. There is no byte-level minimum read rate; see section 6.

### 4.4 Connection exhaustion

- **Surface**: many peers open connections to exhaust file descriptors or
  memory.
- **Mitigation**: the server and HTTP admin each enforce a global
  connection cap of 65536; peers accepted past the cap are rejected
  immediately and counted in the rejected counter. The listener keeps
  running.

### 4.5 Configuration interface abuse

- **Surface**: an attacker who can reach the admin endpoint tries to set
  unknown, dangerous or out-of-range parameters.
- **Mitigation**:
  - Only the seven allowlisted keys (see `docs/config_spec.md` section 3.1)
    are accepted; unknown keys are rejected.
  - Every accepted value is range-checked before anything is applied; one
    bad key rejects the whole request, so no partial configuration lands.
  - High-risk keys (listen port, frame size, endpoint, RPC frame cap) are
    read-only and answered `400`.
  - The applied snapshot is versioned, and changes are delivered through a
    single change callback.
  - The route is behind a shared bearer token whenever one is configured, and
    `start()` refuses an address outside the loopback interface unless
    `allow_remote` and a token are both set. A refused request applies nothing.

### 4.6 Log flooding

- **Surface**: a peer forces high-volume logging to fill disk or sink
  buffers.
- **Mitigation**: the logger queue is bounded (8192 records); individual
  messages are truncated to 1024 bytes; write failures are counted in
  `dropped_count()`; owned file sinks rotate at 64 MiB. When the queue is
  full the producer applies bounded blocking backpressure rather than
  allocating without limit.

### 4.7 Message amplification and depth explosion

- **Surface**: nested or repeated fields designed to blow up memory or
  stack depth during decode.
- **Mitigation**: nesting depth, repeated element count, string length and
  field number are bounded in the message codec; the JSON parser has its
  own depth and collection limits.

## 5. Read-only and high-risk parameters

The following are deliberately not hot-updatable. A `POST /admin/config`
carrying them is rejected with `400` / `CONFIG_READ_ONLY`:

| Key | Risk if changed at runtime |
| --- | --- |
| `server.listen_port` | Moves the listener; bound port cannot be reassigned safely |
| `server.max_frame_size` | Changes frame sizing after codec and connection setup |
| `server.endpoint` | Binds a different listen address/endpoint |
| `rpc.frame_max_size` | Changes the wire per-frame size cap |

Hot-updatable governance keys are limited to the circuit breaker threshold
and open window, the token bucket rate and burst, and the load balancer
failure threshold and isolation window (ranges in `docs/config_spec.md`).

## 6. Known gaps (not implemented in this revision)

The following are **not** mitigations in the base code. They are listed so
they are not mistaken for existing protection:

1. **No transport encryption.** RPC and admin HTTP run over plain TCP; there
   is no TLS, no certificate verification and no encrypted channel.
2. **The admin endpoint has a single shared bearer token and no identity.** The
   token is checked on `/metrics` and both `/admin/config` routes, a request
   without it is refused with `401`, and the plane refuses to bind beyond the
   loopback interface unless `allow_remote` and a token are both configured.
   What is still missing: no per-user identity, so the token grants every route
   and no request is attributable to a principal; no rotation, expiry or
   revocation (the token is fixed for the lifetime of the server); no
   per-token or per-IP attempt accounting, so offline guessing of a short token
   is not slowed down (use a long random secret); and `/health` is public unless
   `protect_health` is set. There is also no CSRF defence, which matters only if
   a browser can reach the port.
3. **No per-IP or connection-rate limiting.** The 65536 cap is global;
   there is no source-address quota, no accept throttle and no slow-connection
   minimum read rate. (A client-side `ConnectionBudget` caps the summed
   outbound channels across pools, which is a different concern: it protects
   the local process's file descriptors, not the server from a peer.)
4. **No server-side handler isolation or request deadline.** A registered
   service handler runs on the reactor thread. A blocking or long-running
   handler stalls that reactor loop for all its connections; the base
   revision does not automatically dispatch handlers to a business thread
   pool, and there is no per-call server-side deadline that preempts a
   handler.
5. **Streaming RPC and ping are not implemented.** `STREAM_START`,
   `STREAM_MESSAGE`, `STREAM_END`, `STREAM_CANCEL` and `PING` are
   recognized but rejected with `UNSUPPORTED_FRAME_TYPE`; no server
   streaming, client streaming, bidi streaming or keepalive probe exists.
6. **Dynamic config is not auto-applied to existing components.** A valid
   POST only updates the admin snapshot and invokes the change callback.
   Already-constructed circuit breakers, limiters and balancers do not
   adopt new values unless the callback reconfigures them. `RpcClient` exposes
   `balancer()`, `breaker()` and `limiter()` precisely so that callback can
   reach the live objects, but the wiring itself is still the caller's job.
7. **No global client-side connection cap by default.** Pools are capped per
   backend node. `ConnectionBudget` provides an opt-in process-wide ceiling that
   several pools can share, but it is not attached unless the caller passes one
   to `ConnectionPool::set_budget()` or `RpcClientOptions::budget`, and it
   accounts for the channels a pool already holds when it is attached.
8. **No sandboxing of decoded payloads.** Decoded messages and buffers are
   ordinary in-process memory; there is no isolate, seccomp policy or
   resource cgroup around untrusted peers.
9. **Reactor spreading is round-robin, not work stealing.** Connections are
   handed to reactors in accept order, so a reactor slowed by a long handler
   still queues behind its own peers; established connections are never
   rebalanced.
10. **No audit trail for admin changes.** The config version increments and
    the change callback fires, but there is no persistent audit log of who
    changed which key.
11. **Deduplication is bounded, and not exactly-once.** The idempotency store
    replays the first answer for a repeated key within its TTL on the process
    that answered it: an evicted entry, a retry that arrives after the TTL, or a
    retry that lands on another replica runs the handler again. It removes the
    common duplicate — a client retrying a call whose answer was lost — and does
    not make a non-idempotent handler safe to repeat; that stays a property of
    the handler.
