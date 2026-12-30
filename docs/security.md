# Security posture and known gaps

This document lists the boundary checkpoints, enforced upper bounds, DoS
attack surface and existing mitigations of this revision. Only mechanisms
actually implemented in `include/tinyrpc/` are described as mitigations.
Unimplemented or partial protections are collected in section 6, explicitly
marked as **known gap**.

## 1. Scope

The framework covers unary and streaming RPC over a TCP or TLS stream, a
bounded HTTP/1.x admin endpoint, the INI/JSON config parsers, the
descriptor-driven message codec, the server-side interceptor chain
(authentication, authorization, per-identity quota, call audit) and the
process-side governance components (circuit breaker, token bucket, load
balancer, retry budget). None of it is a sandbox: a decoded payload is ordinary
in-process memory, and the gaps under section 6 are what this document asks a
deployment to compensate for.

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
- Routing keys on the exact method token, so a method with no registered route on an
  existing path answers `404`; the `405`/`Allow` rule lands with #113.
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

### 2.5 TLS session resumption

A resumed handshake exchanges neither the certificate chain nor the peer name, so what is
cached, what is re-checked and what a deployment has to keep is stated here rather than
assumed:

- What is cached is the session the server issued -- a TLS 1.3 ticket or a TLS 1.2 session id or
  ticket -- never a verdict about the peer. It is filed under `tls::PeerKey` (the address and port
  reached, the SNI name, the ALPN offered) and offered only to that tuple, so material from one
  peer cannot be presented to another. A change of address, port, name or protocol is a full
  handshake, not a failure.
- A resumed handshake keeps the authentication the first one established: the session was bound
  to the chain and name that were verified then, and the connection is re-keyed under that
  binding. `verify_peer` and `verify_hostname` are read from the same `[tls]` section as always;
  a client that refuses a name refuses it resumed or not, and no path here weakens either check
  to gain a resumption.
- Material that cannot be used is never an error: an unknown ticket key, a ticket past its
  lifetime, or a store entry past its age cap all fall back to a full handshake. The counters
  below are how the two outcomes are told apart.
- Client material lives in memory for the life of the process, is capped at
  `RPC_TLS_SESSION_CACHE_MAX_ENTRIES` entries and `RPC_TLS_SESSION_MAX_AGE_SECONDS` of age, and
  is never written to disk.
- `tls::SessionStore::Counters` is what a deployment reads to check the feature is doing
  anything: `resumed` counts handshakes that resumed, `full` counts those that did not, and
  `hits` / `misses` / `stored` / `expired` / `evicted` say why. `assembly.client_store()` is the
  store a dial through that handle files under, and `SessionStore::publish_to(registry)` puts
  those numbers on the metrics plane as `tinyrpc_tls_session_handshakes_total{result}`,
  `tinyrpc_tls_session_cache_events_total{event}` and `tinyrpc_tls_session_cache_entries`; wire it
  from `AdminServer::set_metrics_refresher`, which runs once per scrape and is the seam this
  exists for. A `resumed` of zero with `misses` moving is a client that never filed material;
  `expired` or `evicted` moving means the caps above are binding.
- Server side the ticket material is either the engine's per-process key -- resumption then dies
  with the process, so every restart and every pool member behind a load balancer costs each
  peer a full handshake -- or the deployment's own file, `[tls] ticket_key`, holding exactly one
  80-byte key (16-byte name, 32-byte AES key, 32-byte HMAC key) written as one line of 160 hex
  characters. Both backends read that same file: OpenSSL uses all three fields and mbedTLS uses
  the AES key and the first four bytes of the name. Rotating means writing a new key; tickets
  wrapped in the old one are refused and the peer pays one full handshake, never an error. The
  format and refusals are in `docs/config_spec.md`.
- `tls::Capabilities::session_reuse` is true on both backends in this tree: each exports a
  finished session, accepts material on the next dial, and reports whether the handshake resumed
  (OpenSSL through `SSL_session_reused`, mbedTLS through its ticket-parse and session-cache
  callbacks). `session_ticket_key` is true on both as well, since both install the same
  deployment key file; a backend that answered false would have `[tls] ticket_key` refused with
  `NOT_SUPPORTED` at startup instead of being accepted and ignored. mbedTLS in the bundled
  configuration resumes over TLS 1.2, because TLS 1.3 is switched off there.

## 3. Enforced upper bounds

### 3.1 Protocol and connection

| Bound | Value | Constant |
| --- | --- | --- |
| Maximum total frame size | 8 MiB | `RPC_FRAME_MAX_TOTAL_SIZE` |
| Maximum payload size | 8 MiB − 24 bytes | `RPC_FRAME_MAX_PAYLOAD_SIZE` |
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
guarded route (and for a token outside its validity window), `429` for a
credential attempt refused by the throttle, `403` for a recognised identity
whose role is below what the route requires, `404` for unknown paths. A
mutation that a page could have produced is refused before its handler runs:
`415` for one of the three form encodings, `403` for an `Origin` that
disagrees with `Host` or for browser evidence without the custom header.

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
| Logger file history | 4 files, live one included | `LOG_MAX_FILES` |
| Timer wheel slots | 512 | `TIMER_WHEEL_SLOT_COUNT` |
| Timer wheel tick | 100 ms | `TIMER_WHEEL_TICK_MS` |
| Thread pool pending tasks | 65536 | `THREAD_POOL_MAX_PENDING_TASK_COUNT` |
| Thread pool workers | 2..64 | `THREAD_POOL_MIN_WORKER_COUNT` / `THREAD_POOL_MAX_WORKER_COUNT` |
| Per method calls in flight | 64 (default bound) | `METHOD_QUOTA_DEFAULT_LIMIT` |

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
  running. A peer that stays under the cap is bounded per network block by
  the built-in peer limiter (see §6 item 3) only once a deployment turns
  `RpcServer::Options::use_peer_limit` on and gives it a budget it can serve.

### 4.5 Configuration interface abuse

- **Surface**: an attacker who can reach the admin endpoint tries to set
  unknown, dangerous or out-of-range parameters.
- **Mitigation**:
  - Only the ten allowlisted keys (see `docs/config_spec.md` section 3.1)
    are accepted; unknown keys are rejected.
  - Every accepted value is range-checked before anything is applied; one
    bad key rejects the whole request, so no partial configuration lands.
  - High-risk keys (listen port, frame size, endpoint, RPC frame cap) are
    read-only and answered `400`.
  - The applied snapshot is versioned, and changes are delivered through a
    single change callback; when a `RuntimeConfigBinder` is attached, its
    two passes make a snapshot all-or-nothing across components, and every
    attempt (applied, refused, invalid) lands in
    `tinyrpc_admin_config_apply_total{outcome=…}` while a refusal or an
    invalid body also leaves an audit line naming the key.
  - The read routes need `viewer`, `POST /admin/config` needs `operator` and
    `POST /admin/drain` needs `admin`, so the credential that reads the
    configuration is not the one that writes it. `start()` refuses an address
    outside the loopback interface unless `allow_remote` and at least one
    identity are both set. A refused request applies nothing.
  - A credential attempt that fails is charged against a per-source-address
    bucket and one plane-wide bucket, and a spent budget is answered `429` with
    `Retry-After` instead of `401`; the two counters are separate
    (`auth_failure_count`, `auth_throttled_count`), so a guesser and a
    misconfigured client do not look the same on a dashboard. The charge happens
    after the comparison, never before it, so a correct credential is not refused
    however much guessing preceded it. See `docs/admin_hardening.md` for the
    numbers and what to alert on.
  - A mutation is checked for shape as well: a form content type is `415`, an
    `Origin` that disagrees with `Host` is `403 cross_origin`, and browser
    evidence without `x-tinyrpc-admin` is `403 missing_csrf_header`. The guard is
    the last step of `authorize`, so it covers every mutating route including one
    added later, and it has no off switch.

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

Hot-updatable governance keys are limited to the log level, the circuit
breaker threshold and open window, the token bucket rate and burst, the three
per-identity quota knobs and the load balancer failure threshold and isolation
window (ranges in `docs/config_spec.md` section 3.1, ten keys in total).

## 6. Known gaps and what each one stops short of

This revision implements part of what a production gateway needs and stops
somewhere short of the rest. Each item below states both halves — what is in the
tree and what it does not cover — so neither half is mistaken for the other:

1. **TLS is configurable and is not bound to call identity.** With
   `TINYRPC_ENABLE_TLS` (on by default) the build links both the OpenSSL and
   mbedTLS adapters; the `[tls]` section of the startup INI selects the provider
   (`provider`, default `openssl`) and whether TLS is used, while
   `TINYRPC_ENABLE_TLS=OFF` links neither library. `tls::make_transport_factory`
   wraps an accepted or dialled descriptor so the record layer sits below
   framing, write backlog and backpressure without any of them knowing. Server
   and client both use it, `verify_peer` and `require_client_certificate` are
   available, and `Session::peer_identity()` reports the authenticated name.
   A client that verifies its peer also compares the name: the certificate is
   checked against `server_name` — DNS names against the subjectAltName dNSName
   entries, IP literals against iPAddress entries, and a certificate that carries
   only a CN no longer matches anything. `verify_peer = true` with an empty
   `server_name` is refused when the context is built, because a chain without a
   name accepts any certificate a trusted CA ever signed; `verify_hostname = false`
   is the documented way to keep the chain check and drop the name check (an IP
   literal, or a certificate whose SAN cannot express the address), and the startup
   log marks such a process `chain-only`. The two providers do not agree on the address
   half yet: OpenSSL compares an IP literal against the iPAddress entries byte for byte
   (`::1` and `0:0:0:0:0:0:0:1` are one address, and `::2` is a different one), while
   mbedTLS 3.5 compares dNSName and CN only and therefore refuses every IP literal. That
   refusal is fail-closed rather than a hole -- the chain is still checked and a name that
   cannot be compared cannot pass -- but a deployment that reaches v6 endpoints by
   address needs the OpenSSL provider, or `verify_hostname = false` with the chain kept.
   Teaching mbedTLS to compare iPAddress entries changes what `tls::Capabilities` has to
   report; while the provider ABI is unreleased that is an appended field rather than a new
   version number, and it stays a separate change rather than a quiet one. What is still missing: a connection with
   no TLS context speaks plaintext; nothing ties the certificate subject to the
   credential a call carries, so an authenticated transport and an authenticated
   call are two independent facts. Rotating the material no longer needs a restart:
   `[tls] reload_interval` re-reads the files on a timer (`tls::Reloader`),
   `POST /admin/tls/reload` does it on demand, and both publish
   `tinyrpc_tls_reload_total{trigger,result}`. A reload replaces the engine and nothing
   else -- `enabled`, `provider` and `role` cannot move under a running listener -- and a
   file that no longer loads leaves the previous engine serving, so a bad rotation is a
   logged warning rather than an outage. Resumption has its own rules: what a resumed
   handshake keeps and what a deployment must configure are §2.5, and the two capability
   bits that gate it are `session_reuse` and `session_ticket_key`. What remains out of reach is revocation: a
   certificate withdrawn by its CA keeps working here until it expires or the process
   restarts with new anchors, because deciding "is this chain still vouched for" needs a
   network this library does not reach out to on its own. The refusals above are executed rather than described:
   `examples/tls_server.cpp` and `examples/tls_client.cpp` start from the shipped ini files,
   and `scripts/tls_example_smoke.sh` asserts that each refusal names the file it read and
   leaves the port unbound.
2. **The admin endpoint authenticates a named identity, and a token can be given a
   window.** A
   credential is an identity table: each entry carries a name, a role and a list of
   tokens, and the plain `auth_token` shortcut becomes one identity named `default`
   with the `admin` role (setting both is refused at `start()`, because two answers
   to "who is this" is a configuration mistake). Roles are ordered
   `viewer` < `operator` < `admin`: `viewer` reads `/metrics`, `GET /admin/config`,
   `/admin/audit` and `/admin/status`, `operator` may also `POST /admin/config`, and
   only `admin` may `POST /admin/drain`. A missing or unrecognised token is `401`; a
   recognised identity below the route's requirement is `403` naming the identity, the
   role held and the role required. Every token of every identity is compared in
   constant time and a match does not end the scan, so the timing reflects how many
   secrets are configured rather than which one matched.

   A token is `AdminToken{id, secret, not_before, expires_at}`, the two instants in
   epoch seconds with `0` meaning "no bound on that side". The window is judged after
   the comparison and an unusable token is still answered `401`, never a distinct
   status, so a caller cannot learn that a secret it guessed is real but expired. That
   refusal is counted apart (`auth_expired_count`) and audited with the identity and
   the token id, and it is **not** charged to the throttle: presenting a token that
   just expired is a rotation that went wrong, not a guess. The clock is the wall
   clock, because "valid until the end of the quarter" is a calendar fact; a step
   backwards can therefore extend a token by the size of the step, which is a visible
   misconfiguration rather than a token that never dies because the host rebooted.

   `set_identities()` replaces the table at runtime — that is how a token is rotated
   without a restart, and the list of tokens per identity is what makes a rotation a
   two-step edit instead of a coordinated one — and the audit record names the identity
   and the token id that acted instead of the plane. `/admin/status` renders each
   identity's name, role, token ids and windows; the secrets themselves are never
   rendered anywhere. `/health` and `/ready` stay public unless `protect_health` is
   set. Failed attempts are throttled by source address and by the plane as a whole
   (`429` plus `Retry-After`), and a mutation is refused when its shape is one a page
   could have produced. What is still missing: no revocation list, so a leaked token
   works until the table is replaced or its window closes; no at-rest protection,
   because the tree has no SHA-256 and TLS is optional, so a presented secret is
   compared against the plaintext the configuration holds; the attempt accounting is
   per source address rather than per token, so guessing spread across many addresses
   meets the plane-wide bucket instead of a per-secret budget; and admin identities are
   not connected to RPC call identity, so a `viewer` token says nothing about which
   callers may call which service.
3. **Per-peer and per-identity quotas ship, and only one of them is installed for you.**
   `governance::PeerRateLimiter` keys a bucket by network block — IPv4 reduced to its
   /24 and IPv6 to its /64, both derived from the address bytes rather than from the text
   a peer writes, so two spellings of one address are one bucket and a v4-mapped peer over
   a v6 socket (`::ffff:a.b.c.d`) counts as the v4 peer it is — with a 200/s refill, a burst of 400, an LRU bound of 4096 keys and 64 in
   flight calls per connection. `governance::IdentityRateLimiter` keys a bucket by the
   identity the auth link resolved (100/s, burst 200, 4096 keys), and charges a call
   with no identity to its peer key instead, so a deployment without auth does not gain
   a second unlimited path. Both are interceptors —
   `make_peer_limit_interceptor`, `make_identity_limit_interceptor` — and the standard
   `RpcServer::Options` can wire the peer one itself: setting `use_peer_limit` installs
   it, with `peer_limit` carrying its four knobs. It is off by default, for the same
   reason `use_identity_limit` is: a budget is a capacity decision, and the library
   cannot know the capacity of the process embedding it. The shipped numbers are far
   below what one peer reaches — a single loopback connection moved 5.1 million calls a
   second in `bm_unary_echo_pipelined` on the machine `bench/baseline.json` was recorded
   on — so a default that sheds refuses clients that are doing their job. A deployment
   that knows its own ceiling turns the switch on and sets the rate; `use_identity_limit`
   stays off because with no auth link in front the identity limiter falls back to the
   peer key at its own tighter 100/s, which would halve the peer budget for every
   deployment that never asked for it. A deployment that hand-wires either limiter into
   `Options::interceptors` while leaving the built-in switch on is refused at
   `start()` with `ALREADY_EXISTS` naming the slot, rather than running two buckets
   that both hold capacity — set the switch off to keep the hand-wired one.
   A third interceptor, `make_limit_interceptor`, is a capacity bound rather than a
   rate: it holds a method to a number of calls in flight at once, with a bound per
   method and a default (`METHOD_QUOTA_DEFAULT_LIMIT`, 64) for the rest, and
   `Options::use_method_quota` wires it the same way the peer switch wires the peer
   bucket. It is off by default for the same reason, and it bounds a method's share of
   the shared pool rather than reserving a worker for anyone: the guarantee that a
   saturated method leaves another one answerable holds only while the overrides sum
   below `worker_count`, which is what `service_workers` is for when it does not. A
   refusal is `RESOURCE_EXHAUSTED`, on the server and on the wire, plus a single DEBUG
   line, because a retry hint has nowhere to travel in a native reply frame. The identity quota's three knobs are also the `rate_limiter.identity_*` keys; the
   peer limiter's are constructor options with no config key, and the standalone token
   bucket behind `rate_limiter.rate_per_second` is a third shed, per deployment rather
   than per peer. Refusals are visible: `tinyrpc_rpc_peer_shed_total{reason=…}` splits
   rate from in-flight because the two are fixed differently,
   `tinyrpc_rpc_identity_shed_total` counts the identity shed,
   `tinyrpc_rpc_method_quota_shed_total{method=…}` counts the calls a spent per method
   quota turned away, and
   `tinyrpc_rpc_governance_builtin_wired{link=…}` reports whether the runtime wired
   each link, the zero included. What is still missing: nothing throttles `accept()`
   itself, so a SYN flood is answered by the kernel backlog and the connection cap
   rather than by a rate; there is no minimum read rate for an accepted-but-slow
   connection (the idle wheel reaps it, it does not accelerate it); and the identity
   key is whatever the auth link wrote, so that quota is only as trustworthy as the
   link.
4. **Handler isolation is opt-in, and a deadline does not preempt a handler.**
   `RpcServer::Options::worker_count` (default `0`) moves async handlers to a
   bounded pool, and `service_workers` gives a named service a pool of its own,
   capped by `SERVER_MAX_SERVICE_POOL_COUNT`; with the default `0` every handler
   runs inline on the reactor thread that received the frame, and one blocking
   handler still stalls the connections that share that reactor. Deadlines are
   enforced around the handler rather than inside it: a request that arrives
   expired is answered `DEADLINE_EXCEEDED` without being dispatched, and one that
   expires while its async handler runs is answered by a wheel timer, its
   in-flight slot returns, and the answer the handler eventually produces is
   dropped. The same slot comes back when the connection closes, when a stream is
   cancelled or hits its deadline, and when `shutdown(grace)` retires a call it can
   no longer wait for; what does not come back early is the worker. Nothing
   interrupts the handler itself — a slow one keeps its worker until it returns.
5. **Streaming is implemented; keepalive is negotiated but never probed.**
   `STREAM_START`, `STREAM_MESSAGE`, `STREAM_END` and `STREAM_CANCEL` are served
   on both sides, with server, client and bidi streams, a per-stream byte window
   when the peer advertises `RPC_FEATURE_STREAM_WINDOW`, per-connection and
   per-stream caps, a deadline timer and cancellation that wakes a handler parked
   in `recv`. The timer is armed when a `STREAM_START` is admitted and cancelled when
   the stream settles, and a timer that fires for a stream already over does nothing:
   the request id is the peer's to choose and to reuse. What is missing: `PING` only exchanges the version range and feature
   bits when a connection opens or re-negotiates, and nothing sends a periodic
   probe, so a half-open peer is noticed by the idle deadline or a failed write
   rather than by a keepalive timeout.
6. **Dynamic config reaches the live objects only through a binder the caller fills
   in.** A valid POST updates the admin snapshot and invokes the change callback; the
   binder (`governance::RuntimeConfigBinder`, attached through
   `AdminServerOptions::config_binder`) is what turns that callback into a two-pass
   apply — every `check` first, then the commits in phase order — so a refused snapshot
   leaves every component on the value it already had. `RpcClient` exposes `balancer()`,
   `breaker()` and `limiter()` precisely so the entries can reach the live objects, but
   the entries themselves are still the caller's job: the runtime does not enumerate a
   client's breakers and register them. A key with neither a binder entry nor an
   applier adopter stays snapshot-only.
7. **A client-side connection cap is on by default, and it is process wide.** Every
   `RpcClient` pool charges against `shared_connection_budget()` (256 channels,
   `CLIENT_DEFAULT_CONNECTION_BUDGET`) unless `RpcClientOptions::budget` names another
   one or `use_shared_budget` is set false, and the per node cap still applies under it.
   A budget attached after channels are open charges them, so the two views never
   disagree. `ConnectionBudget::refused_count()` counts the refusals the budget itself
   caused, which is what makes a process wide squeeze distinguishable from one pool
   exhausting its own node cap.
8. **No sandboxing of decoded payloads.** Decoded messages and buffers are
   ordinary in-process memory; there is no isolate, seccomp policy or
   resource cgroup around untrusted peers.
9. **Reactor spreading is round-robin, not work stealing.** Connections are
   handed to reactors in accept order, so a reactor slowed by a long handler
   still queues behind its own peers; established connections are never
   rebalanced.
10. **The audit trail names a principal, and the durable copy is a sink you attach
    with a durability policy.** Every administrative decision appends a record —
    `service`, `method`, `caller`, `role`, `token_id`, `peer`, `config_version`,
    `scope`, `detail`, the connection and request ids and the outcome — to an
    `audit::RingLog` that `GET /admin/audit` pages over, and `set_audit_sink` sends
    the same records wherever an application wants them. A refused credential is
    written too, with the caller spelled `anonymous`; one refusal episode leaves one
    line rather than one per attempt, because a guesser able to flush a bounded ring
    would erase the record of what the operator did, which is the one thing the ring
    exists for.
    `audit::AsyncFileSink` is the shipped durable copy: a bounded queue
    (`AUDIT_ASYNC_QUEUE_CAPACITY`), one writer thread, one `fwrite` per batch, size
    rotation keeping `AUDIT_FILE_MAX_FILES` files, and `Durability` choosing when a
    line is `fsync`ed — `EveryRecord`, `SyncCritical` (the default: the non-OK
    outcomes, which are the lines an operator reads after an incident),
    `OnRotation`, `OnShutdown`. A full queue is a counted drop, and the dropped
    record still consumes its sequence number, so the gap in the file is how a
    reader learns something is missing. What is still missing: those drop counters
    are on the sink and not published to a metrics registry, so a scrape cannot see
    them yet; the ring is still process memory, so `/admin/audit` answers nothing
    after a restart and its retention is its capacity (`AUDIT_RING_CAPACITY`); and
    the durability of the default is "one batch plus whatever was not synced", which
    is a bounded loss rather than an acknowledgement per line.
11. **Deduplication is bounded, and not exactly-once.** The idempotency store
    replays the first answer for a repeated key within its TTL on the process
    that answered it: an evicted entry, a retry that arrives after the TTL, or a
    retry that lands on another replica runs the handler again. It removes the
    common duplicate — a client retrying a call whose answer was lost — and does
    not make a non-idempotent handler safe to repeat; that stays a property of
    the handler.
