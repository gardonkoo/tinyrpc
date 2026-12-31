# Configuration specification

This document lists every configuration key supported in the base revision:
the static startup INI keys and the runtime HTTP admin keys. Names, defaults
and ranges are taken from `include/tinyrpc/config/ini.hpp`,
`include/tinyrpc/rpc/rpc_server.hpp`,
`include/tinyrpc/rpc/connection_pool.hpp`,
`include/tinyrpc/net/connection_manager.hpp`,
`include/tinyrpc/concurrency/thread_pool.hpp`,
`include/tinyrpc/log/logger.hpp`,
`include/tinyrpc/trace/config.hpp` and `include/tinyrpc/http/admin_server.hpp`.

## 1. INI dialect

The startup configuration is parsed by `IniDocument` (`config/ini.hpp`), a
deliberately small INI dialect:

- Sections: `[section]`; keys: `key = value`; comments start with `;` or
  `#`. Blank lines are skipped.
- Whitespace around section names, keys and values is trimmed. CRLF input
  is accepted.
- A repeated key overwrites the earlier value; the later entry wins and a
  warning is logged.
- Nested sections and multi-line values are not supported. A key before any
  section header fails the whole document.
- Names (`section`, `key`) are ASCII letters, digits, `_`, `.` and `-` only.

### 1.1 Parser bounds

| Bound | Value | Constant |
| --- | --- | --- |
| File size | 256 KiB | `INI_MAX_FILE_SIZE` |
| Line length | 1024 bytes | `INI_MAX_LINE_LENGTH` |
| Section count | 64 | `INI_MAX_SECTION_COUNT` |
| Keys per section | 128 | `INI_MAX_KEY_COUNT_PER_SECTION` |
| Key length | 64 bytes | `INI_MAX_KEY_LENGTH` |
| Value length | 512 bytes | `INI_MAX_VALUE_LENGTH` |

### 1.2 Typed accessors and errors

- `get(section, key)` returns the raw string value, or
  `CONFIG_KEY_NOT_FOUND` when the section or key is absent.
- `get_int(section, key)` parses a base-10 `int64`. A non-numeric body is
  `CONFIG_PARSE_ERROR`; a value outside `int64` range is
  `CONFIG_VALUE_OUT_OF_RANGE`.
- `get_bool(section, key)` accepts `true` / `1` / `yes` / `on` and
  `false` / `0` / `no` / `off` case-insensitively; anything else is
  `CONFIG_PARSE_ERROR`.
- `get_double(section, key)` parses a decimal floating point value with the
  same arithmetic grammar as `strtod` minus leading whitespace (`0.25`,
  `1`, `1e-3`). Junk is `CONFIG_PARSE_ERROR`; a value the `double` cannot
  hold is `CONFIG_VALUE_OUT_OF_RANGE`. `inf` / `nan` parse successfully
  because they are valid doubles — rejecting them is the caller's decision,
  and the one ratio setting in this library does reject them.
- Document-level overloads (file, line, section, key count) fail with
  `LIMIT_EXCEEDED`; a malformed line fails with `CONFIG_PARSE_ERROR`.

## 2. Startup INI keys

The core library does not ship a single config loader that wires every key
automatically; components expose options structs, and the sample files
(`examples/server.ini`, `examples/client.ini`) show the keys those options
consume.

### 2.1 Server section `[server]`

| Key | Type | Default | Range / notes | Component |
| --- | --- | --- | --- | --- |
| `listen` | string | none (required) | `host:port`; port 0 lets the kernel choose an ephemeral port | `RpcServer::start(ip, port)` / `ConnectionManager` |
| `max_connections` | integer | 65536 (`SERVER_MAX_CONNECTION_COUNT`) | 1..65536; 0 normalized to 1 | `ConnectionManager::Options.max_connections` |
| `idle_timeout_ms` | integer | 120000 (`SERVER_CONNECTION_IDLE_TIMEOUT_SECONDS * 1000`) | 0 disables the idle deadline; otherwise positive | `ConnectionManager::Options.idle_timeout_ms` |
| `idle_sweep_interval_ms` | integer | 1000 (`CONNECTION_IDLE_SWEEP_INTERVAL_MS`) | Positive; 0 normalized to default | `ConnectionManager::Options.idle_sweep_interval_ms` |
| `tick_ms` | integer | 100 (`TIMER_WHEEL_TICK_MS`) | Positive; 0 normalized to default | `ConnectionManager::Options.tick_ms` |

### 2.2 Thread pool section `[thread_pool]`

| Key | Type | Default | Range / notes | Component |
| --- | --- | --- | --- | --- |
| `min_workers` | integer | 2 (`THREAD_POOL_MIN_WORKER_COUNT`) | 1..64; 0 normalized to 1 | `ThreadPool::Options.min_workers` |
| `max_workers` | integer | 64 (`THREAD_POOL_MAX_WORKER_COUNT`) | At least `min_workers`; otherwise clamped to it | `ThreadPool::Options.max_workers` |
| `queue_capacity` | integer | 65536 (`THREAD_POOL_MAX_PENDING_TASK_COUNT`) | At least 1; 0 normalized to 1 | `ThreadPool::Options.queue_capacity` |
| `idle_timeout_ms` | integer | 60000 (`THREAD_POOL_IDLE_TIMEOUT_MS`) | At least 1; 0 normalized to 1 | `ThreadPool::Options.idle_timeout_ms` |

### 2.3 Log section `[log]`

| Key | Type | Default | Range / notes | Component |
| --- | --- | --- | --- | --- |
| `level` | string | `info` (`Level::INFO`) | `trace`, `debug`, `info`, `warn`, `error`, `fatal`, `off` | `AsyncLogger::set_level` |
| `file` | string | none (stderr sink) | Append path; opening fails with `LOG_SINK_OPEN_FAILED` and the previous sink stays active. The file keeps a numbered history beside it, `.1`..`.max_files-1` | `AsyncLogger::set_file` |
| `console` | bool | `false` | `true` writes to stderr; `false` follows the file sink choice | `AsyncLogger::set_console` |

How much history a file keeps is a code-level policy rather than a key, because it is a bound
on what a process can cost the disk and the process should not be able to raise it by reading
its own configuration: `LogFilePolicy` defaults to `LOG_MAX_FILE_SIZE` per file and
`LOG_MAX_FILES` files in total, the live one included. A rotation happens on a batch boundary
and never cuts a line, a generation that cannot be moved costs the answer to one write, and a
write that cannot land is counted in `AsyncLogger::dropped_count()`.

Two further bounds are off by default and belong to the same object, because all four are
decided at a rotation on the thread that writes the log: the writer while the logger runs, the
caller while it does not, so a synchronous line written from a reactor does its rotation there.
`max_age` drops a generation older than it and rotates a live file that old even when it is
nowhere near full, judged by the file's own last write -- so a service writing a line a day still
gets a history instead of the same file forever. A rotation is the only moment the sink can act,
and a quiet log reaches none, so `AsyncLogger` asks for the age check on every wake that found
nothing to write, which is the flush interval it already wakes on. `compressor` names a
`codec::Compressor` and compresses each generation as it rotates: the roll produces the plain
file, the codec's block is written beside it under the codec's suffix (`.gz` for gzip), and only
then is the plain one removed. The live file stays plain and appendable, a generation that cannot
be compressed stays where the roll put it, and both outcomes are counted --
`RotatingFileSink::compressed()` and `compression_failures()`.

A history the sink cannot keep is counted rather than fatal. A name that cannot be removed, a
rename the volume refuses, a plain generation a successful compression could not clean up after,
and a roll that did not land all go into `RotatingFileSink::history_failures()`, and `rotations()`
counts only the rotations that landed. A rotation that did not land is not retried by the next
batch -- every batch would pay the whole failed shift again -- but by the age sweep, which runs
when the log has no line to write; writes keep landing in the live file meanwhile, past the size
bound. `AsyncLogger` writes one `WARN` line about it when one of those counts moves, at most once
per `DIAGNOSTIC_LOG_INTERVAL_MS`, straight to the sink rather than through its own queue.

### 2.4 Client section `[client]`

Sample file: `examples/client.ini`.

| Key | Type | Default | Range / notes | Component |
| --- | --- | --- | --- | --- |
| `host` | string | none (required) | Backend hostname or IPv4 address | `RpcChannel` / `ConnectionPool` |
| `port` | integer | none (required) | `uint16_t` TCP port | `RpcChannel` / `ConnectionPool` |
| `max_connections` | integer | 64 (`CLIENT_MAX_CONNECTION_PER_NODE`) | Per-node channel cap; 0 normalized to 1 | `ConnectionPoolOptions.max_connections` |
| `connect_timeout_ms` | integer | 1000 (`CLIENT_DEFAULT_CONNECT_TIMEOUT_MS`) | Connect deadline for a lazily opened channel | `ConnectionPoolOptions.connect_timeout_ms` |
| `request_timeout_ms` | integer | 3000 (`CLIENT_DEFAULT_REQUEST_TIMEOUT_MS`) | Per-call deadline; 0 normalized to default | `ConnectionPoolOptions.request_timeout_ms` |
| `idle_timeout_ms` | integer | 5000 (`CLIENT_CONNECTION_IDLE_TIMEOUT_MS`) | Channels idle past this are closed instead of reused; a parked socket is also proved alive by a non-blocking peek before it is lent | `ConnectionPoolOptions.idle_timeout_ms` |

### 2.5 Trace section `[trace]`

Sample file: `examples/server.ini`. Parsed by `trace::parse_trace_options`
(`include/tinyrpc/trace/config.hpp`) and turned into a pipeline by
`trace::make_trace_pipeline`; `RpcServer::Options` takes the two halves as
`sampler` / `exporter`, `RpcClient::set_trace_pipeline` takes the same pair.
The section is optional — a document without it is a disabled pipeline with the
defaults below.

| Key | Type | Default | Range / notes | Component |
| --- | --- | --- | --- | --- |
| `enabled` | bool | `false` | The switch. Off means no span, no minted id and no extra clock read on the request path | `TraceOptions::enabled` |
| `endpoint` | string | none | `host:port` of the OTLP/HTTP collector; required once `enabled` is true, port 1..65535. Host is what `http::HttpClient` accepts, an IPv4 literal | `TraceOptions::endpoint` |
| `service_name` | string | `tinyrpc` | 1..128 bytes (`TRACE_MAX_SERVICE_NAME_LENGTH`); written as the `service.name` resource attribute | `OtlpHttpExporterOptions::service_name` |
| `path` | string | `/v1/traces` | Must start with `/`, 1..256 bytes (`TRACE_MAX_HTTP_PATH_LENGTH`); OTLP/HTTP carries the signal in the path | `OtlpHttpExporterOptions::path` |
| `sample_ratio` | double | 1.0 | 0..1, finite; quantized to 1/10000 (`TRACE_SAMPLE_BUCKET_COUNT`). 0 and 1 pick a sampler that skips the hash | `RatioSampler` / `AlwaysOnSampler` / `NeverSampleSampler` |
| `batch_max_spans` | integer | 256 (`TRACE_BATCH_MAX_SPANS`) | 1..4096 (`TRACE_CONFIG_MAX_BATCH_SPANS`); records per POST | `BatchExporterOptions::max_batch` |
| `batch_queue_max_spans` | integer | 8192 (`TRACE_BATCH_QUEUE_MAX_SPANS`) | At least `batch_max_spans`, at most 65536 (`TRACE_CONFIG_MAX_QUEUE_SPANS`); a full queue drops and counts | `BatchExporterOptions::max_queue` |
| `flush_interval_ms` | integer | 500 (`TRACE_BATCH_FLUSH_INTERVAL_MS`) | 1..60000 (`TRACE_CONFIG_MAX_FLUSH_INTERVAL_MS`); longest a span waits in an idle process | `BatchExporterOptions::flush_interval_ms` |
| `connect_timeout_ms` | integer | 1000 (`CLIENT_DEFAULT_CONNECT_TIMEOUT_MS`) | 1..60000 (`TRACE_CONFIG_MAX_HTTP_TIMEOUT_MS`); connect deadline of one POST | `HttpClientOptions::connect_timeout_ms` |
| `request_timeout_ms` | integer | 3000 (`CLIENT_DEFAULT_REQUEST_TIMEOUT_MS`) | 1..60000; write and read deadline of one POST | `HttpClientOptions::write_timeout_ms` / `read_timeout_ms` |

Notes:

- A key that is present but unreadable fails the section
  (`CONFIG_PARSE_ERROR` / `CONFIG_VALUE_OUT_OF_RANGE`) instead of leaving a
  default behind: starting with a sample rate nobody asked for is worse than
  not starting. Unknown keys in the section are ignored, because the INI
  dialect carries no schema anywhere in this project.
- Values are validated whether or not `enabled` is true, so a section that
  could not be honoured is refused at startup rather than on the day someone
  flips the switch. The only check that follows the switch is the presence of
  `endpoint`.
- A missing `endpoint` with `enabled = true` is `CONFIG_KEY_NOT_FOUND`. An
  `endpoint` without a port, or with an empty host, is `CONFIG_PARSE_ERROR`; a
  port outside 1..65535 is `CONFIG_VALUE_OUT_OF_RANGE`.
- `endpoint` set while `enabled` is false is accepted with a warning: the
  address is kept, and turning tracing on is then a one-word edit.
- Unlike the pool and timeout keys above, `0` is not normalized to the default
  for the batch knobs: those numbers describe a queue, and zero of them is a
  configuration error rather than a request for the default.

### 2.6 TLS section `[tls]`

Sample file: `examples/server.ini`. Parsed by `tinyrpc::tls::parse_tls_settings`
(`include/tinyrpc/net/tls/config.hpp`) into `TlsSettings`, the same struct the
programmatic interface takes. The section is optional — a document without it
is a plain TCP listener with the defaults below.

The programs that read this section are `examples/tls_server.cpp` and
`examples/tls_client.cpp` (built with `-DTINYRPC_BUILD_EXAMPLES=ON`): one serves a request from
`examples/server.ini`, the other dials from `examples/client.ini`, and a section this build
cannot honour stops the process before a listener exists, naming the file and the key it read.
`scripts/tls_example_smoke.sh` runs that pair on both providers and asserts the refusals, which
is what keeps this section from drifting away from the only readers it has.

| Key | Type | Default | Range / notes | Component |
| --- | --- | --- | --- | --- |
| `enabled` | bool | `false` | The switch. Off means the listener is plain TCP: nothing is advertised on the port and no material is read | `TlsSettings::enabled` |
| `provider` | string | `openssl` | A name from `available_providers()`; must not be empty | `TlsSettings::provider` |
| `role` | string | `server` | `server` \| `client` | `Options::role` |
| `certificate_chain` | string | none | PEM chain; required for an enabled `server`, unused by a client | `Options::certificate_chain` |
| `private_key` | string | none | PEM private key; required for an enabled `server`, unused by a client | `Options::private_key` |
| `trusted_ca` | string | none | PEM trust anchors; required for a `client` that verifies, unused by a server | `Options::trusted_ca` |
| `require_client_certificate` | bool | `false` | Server only: demand a certificate from the peer | `Options::require_client_certificate` |
| `verify_peer` | bool | `true` | Client only: check the peer's chain against `trusted_ca` | `Options::verify_peer` |
| `verify_hostname` | bool | `true` | Client only: compare the certificate with `server_name`. Setting it to `false` keeps the chain check and drops the name check, which is the only way to reach an IP literal or a certificate without a usable SAN | `Options::verify_hostname` |
| `min_version` | string | `1.2` | `1.2` \| `1.3`; refused at startup if the backend cannot reach it | `Options::min_version` |
| `alpn` | string | empty | Comma separated protocol names, most wanted first. Empty entries are refused; the value is capped by `INI_MAX_VALUE_LENGTH` | `Options::alpn` |
| `server_name` | string | empty | Client only: the name sent in SNI and checked against the certificate | `Options::server_name` |
| `ticket_key` | string | none | Server only: a file holding one 80-byte key written as one line of 160 hex characters -- 16-byte name, 32-byte AES key, 32-byte HMAC key. Read by both OpenSSL and mbedTLS. Empty keeps the backend's per-process key, which a restart discards. Rotating means writing a new key; tickets wrapped in the old one fall back to a full handshake. A missing, truncated, multi-line or repeated-byte file is refused with `INVALID_ARGUMENT`. A client that sets it is refused whichever built the settings -- `CONFIG_VALUE_OUT_OF_RANGE` from the INI reader, `INVALID_ARGUMENT` when built by hand -- and a backend whose `session_ticket_key` capability is false refuses the section with `NOT_SUPPORTED` | `Options::ticket_key` |
| `reload_interval` | int | `0` | Seconds between re-reads of the material; `0` means never. `1`-`86400`, anything else is `CONFIG_VALUE_OUT_OF_RANGE` | `TlsSettings::reload_interval` |

Notes:

- **A key this section does not know is an error.** Every other section ignores
  keys it does not read, because the INI dialect carries no schema; `[tls]`
  cannot afford that tolerance, since a misspelled `certificate_chn` would leave
  `certificate_chain` empty and change what the process does without saying so.
  The refused key is named in the log and the error is `CONFIG_PARSE_ERROR`. The
  exhaustive list is `tinyrpc::tls::keys::KNOWN_KEYS`.
- Values are validated whether or not `enabled` is true, so a section that could
  not be honoured is refused at startup rather than on the day someone flips the
  switch. Only the presence checks follow the switch: an enabled `server` needs
  `certificate_chain` and `private_key`, and a `client` with `verify_peer = true`
  needs `trusted_ca`; a missing one is `CONFIG_KEY_NOT_FOUND`. A disabled section
  therefore needs no material, which is what keeps a commented-out block startable.
- An unparsable boolean, an unknown `role` or `min_version`, an empty `provider`
  and an empty `alpn` entry are all `CONFIG_PARSE_ERROR`, whether or not the
  switch is on. Values are never silently replaced by their default.
- `alpn` is what this process offers; it is not what the peer may end up with. A
  listener that serves HTTP/2 must offer `h2` (`tls::ALPN_H2`), because both
  HTTP/2 ends refuse a handshake that settled on anything else: the refusal is
  `TLS_ALPN_MISMATCH`, it happens before the first frame, and a server-side one
  means the connection is never created. Each refusal is counted in
  `tinyrpc_tls_alpn_rejections_total{side,protocol}`. A handshake that
  negotiated nothing is a refusal on a listener that terminates TLS -- RFC 9113
  section 3.2 makes `h2` the ALPN of `https`, so an `https` peer that settled on
  nothing declined -- and it stays admitted on a plaintext listener, where the
  empty string means h2c prior knowledge. That is the whole rule; requiring the
  peer to offer `h2` when this process offers something else is not made here.
- The section is the only source of these settings. There is no environment
  variable and no `POST /admin/config` key for them: what a process trusts is a
  deployment decision, and it belongs in the same file as the rest of them.
- `reload_interval` is the one key in this section a running process acts on more than once,
  and it is a policy about the material rather than a property of the engine. `0` -- the default,
  and what an absent key means -- reads the files once at startup and never again. A non-zero
  value re-reads `certificate_chain`, `private_key` and `trusted_ca` every that many seconds
  (`tls::Reloader`, which owns its thread), and `POST /admin/tls/reload` does the same on demand.
  A reload replaces the engine and nothing else: `enabled`, `provider` and `role` describe a
  listener that is already running, an attempt to change one is refused with `INVALID_ARGUMENT`,
  and the engine in force keeps serving. That refusal is why the section stays the only source of
  these settings -- rotation is not a second way to configure a process. A re-read that fails is
  logged against the file that refused it and counted in
  `tinyrpc_tls_reload_total{trigger,result}` (`ok`, `failed`, or `off` for a target with no
  material); the previous engine stays in place, so a truncated certificate is a warning rather
  than an outage.
- The handshake deadline is deliberately not a key in this section, because it does not
  describe the material: it bounds a connection that has not produced plaintext yet, whatever
  the record layer is. `ConnectionManager::Options::handshake_timeout_ms` carries it
  (`CONNECTION_HANDSHAKE_TIMEOUT_MS`, 10 s, `0` disables), armed once when the connection is
  accepted and never refreshed, so a peer that trickles handshake bytes cannot outlive it.

### 2.7 HTTP server keep-alive (programmatic interface only)

The HTTP server's keep-alive behaviour has **no static INI key and no dynamic
admin key**. It is configured entirely through the `HttpServer` programmatic
interface (`http/http_server.hpp`):

| Option / setter | Type | Default | Notes |
| --- | --- | --- | --- |
| `Options::keep_alive_enabled` / `set_keep_alive_enabled(bool)` | bool | `true` | `false` restores one-request-per-connection mode; every response carries `Connection: close` |
| `Options::keep_alive_idle_timeout_ms` / `set_keep_alive_idle_timeout_ms(uint32_t)` | `std::uint32_t` | `HTTP_KEEP_ALIVE_TIMEOUT_SECONDS * 1000` (10000 ms) | Idle deadline for a reused connection, armed by a `TimerWheel`; 0 disables the idle deadline |
| `Options::max_requests_per_connection` / `set_max_requests_per_connection(size_t)` | `std::size_t` | `HTTP_KEEP_ALIVE_MAX_REQUESTS_PER_CONNECTION` (1000) | A connection serves at most this many requests before the response carries `Connection: close` |

These are C++ constructor options or setters called before `start()`; they are
not parsed from any INI section and cannot be changed through
`POST /admin/config`.

## 3. HTTP dynamic configuration

The admin server (`http/admin_server.hpp`) exposes `GET /admin/config` and
`POST /admin/config`. The POST body must be a JSON object. Every key is
validated first: if any key is unknown, read-only or out of range, the whole
request is rejected with `400` and nothing is applied. On success the
snapshot is replaced, the version is bumped and the change callback receives
the new `(version, snapshot)`.

The body is text, not a byte bag, in both directions. A string in a POST body
must be valid UTF-8 and must not contain a NUL, escaped or literal: a fragment
of a character is something no consumer of a key or a value can act on, and a
NUL truncates the value for anything that still treats a string as a C string.
Both are rejected as `CONFIG_PARSE_ERROR`. What this server writes back -- the
snapshot from `GET /admin/config`, an echoed key in an error, a value in a
refusal -- escapes every control byte and replaces a byte that is not part of a
valid sequence with U+FFFD, so the answer is always a document a parser will
read. The replacement is lossy by design: a corrupt peer identity or label
value is worth seeing, and the marker says which byte was.

### 3.1 Hot-updatable keys

| Key | Type | Allowed values / range | Component |
| --- | --- | --- | --- |
| `log.level` | string | `trace`, `debug`, `info`, `warn`, `error`, `fatal`, `off` | Logger level |
| `circuit_breaker.failure_threshold` | integer | 1..100000 | Circuit breaker failure threshold |
| `circuit_breaker.open_window_ms` | integer | 1..3600000 | Circuit breaker open window, ms |
| `rate_limiter.rate_per_second` | number | Greater than 0 and at most `1.0e9` | Token bucket refill rate |
| `rate_limiter.burst` | number | 1.0..`1.0e9` | Token bucket burst capacity |
| `rate_limiter.identity_rate_per_second` | number | Greater than 0 and at most `1.0e9` | Refill rate of each caller identity's bucket |
| `rate_limiter.identity_burst` | number | 1.0..`1.0e9` | Burst capacity of each caller identity's bucket |
| `rate_limiter.identity_max_keys` | integer | 1..65536 | Identities the per identity quota keeps a bucket for |
| `load_balancer.failure_threshold` | integer | 1..100000 | Backend isolation failure threshold |
| `load_balancer.isolation_window_ms` | integer | 1..3600000 | Backend isolation window, ms |

Validation errors map to `ErrorCode`: wrong JSON type
(`CONFIG_TYPE_MISMATCH`), value out of range (`CONFIG_VALUE_OUT_OF_RANGE`),
unknown key (`CONFIG_KEY_NOT_FOUND`).

### 3.2 Read-only keys

The following keys cannot be changed at runtime. A POST carrying any of them
is rejected with `400` and `CONFIG_READ_ONLY`; they need a restart to take
effect.

| Key | Why read-only |
| --- | --- |
| `server.listen_port` | Moves the listener; changing the bound port at runtime is not supported |
| `server.max_frame_size` | Frame sizing is fixed at codec/connection setup |
| `server.endpoint` | Binds a different listen endpoint |
| `rpc.frame_max_size` | Per-frame wire size cap, fixed in the codec |

### 3.3 Validation notes

- The range limits above are the ones enforced by `admin_server.hpp` in this
  revision. `docs/http_admin_api.md` lists older, tighter ranges
  (threshold 1..1000, window 1..600000, limiter 1..1000000); the code's
  wider ranges are the runtime contract here.
- A valid change is stored in the admin snapshot whether or not anything
  adopts it. Pushing the new value onto a live component takes one of two
  things, and the binder is the one that makes a snapshot behave as a unit.
- `governance::RuntimeConfigBinder` (`runtime_config_binder.hpp`) is driven by
  `AdminServerOptions::config_binder`. It holds one `RuntimeConfigEntry` per
  key, each split into a pure `check` and a `commit`, and applies a POST in
  two passes: every key's `check` runs first, then the commits run in
  `ConfigPhase` order (`LIMIT`, then `GUARD`, then `PLACEMENT`, registration
  order inside a phase). A snapshot with one bad key therefore changes
  nothing at all, and no component is ever judged by a value the process has
  not adopted yet — a bucket widens before a breaker is armed, and both move
  before anything that only consumes them.
- A `check` that returns a reason turns the POST into `400`
  (`{"error":"config refused","key":…,"reason":…,"version":…}`) with the
  version unchanged, so a refused snapshot is not a version bump. The refusal
  is audited (`scope=admin.config`) and counted, which is the only trace an
  otherwise no-op request leaves.
- Keys the binder does not claim fall through to the `ConfigApplier`
  registered with `set_change_callback`, as before. Registering both a binder
  entry and an applier adopter for the same key is refused at start rather
  than resolved by order.
- `RpcServer` publishes what its own wiring did: `tinyrpc_rpc_peer_shed_total`
  and `tinyrpc_rpc_identity_shed_total` by reason,
  `tinyrpc_rpc_governance_builtin_wired{link=…}` as a gauge that reports the
  zero too, and on the admin side `tinyrpc_admin_config_apply_total{outcome=…}`
  with `tinyrpc_admin_config_version`. See `docs/security.md` §3.4 for the
  default wiring these describe.
- The admin endpoint authenticates every route but `/health`: a credential is a
  table of identities with roles, `401`/`403` are distinguished on purpose, and
  `start()` refuses an address outside the loopback interface unless
  `allow_remote` and at least one identity are both configured. What it does not
  do is terminate TLS itself -- bind it to `127.0.0.1`, or put it behind a proxy
  that does. See `docs/security.md` for the threat model and known gaps, and
  `docs/admin_hardening.md` for the deployment rules (throttle, CSRF, token
  windows, audit durability).
