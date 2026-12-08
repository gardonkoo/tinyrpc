# Configuration specification

This document lists every configuration key supported in the base revision:
the static startup INI keys and the runtime HTTP admin keys. Names, defaults
and ranges are taken from `include/tinyrpc/config/ini.hpp`,
`include/tinyrpc/rpc/rpc_server.hpp`,
`include/tinyrpc/rpc/connection_pool.hpp`,
`include/tinyrpc/net/connection_manager.hpp`,
`include/tinyrpc/concurrency/thread_pool.hpp`,
`include/tinyrpc/memory/memory_pool.hpp`, `include/tinyrpc/log/logger.hpp`
and `include/tinyrpc/http/admin_server.hpp`.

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
| `reuse_port` | bool | `false`; forced `true` when the server pool runs more than one reactor | `true` / `false` | `ConnectionManager::Options.reuse_port` |

### 2.2 Thread pool section `[thread_pool]`

| Key | Type | Default | Range / notes | Component |
| --- | --- | --- | --- | --- |
| `min_workers` | integer | 2 (`THREAD_POOL_MIN_WORKER_COUNT`) | 1..64; 0 normalized to 1 | `ThreadPool::Options.min_workers` |
| `max_workers` | integer | 64 (`THREAD_POOL_MAX_WORKER_COUNT`) | At least `min_workers`; otherwise clamped to it | `ThreadPool::Options.max_workers` |
| `queue_capacity` | integer | 65536 (`THREAD_POOL_MAX_PENDING_TASK_COUNT`) | At least 1; 0 normalized to 1 | `ThreadPool::Options.queue_capacity` |
| `idle_timeout_ms` | integer | 60000 (`THREAD_POOL_IDLE_TIMEOUT_MS`) | At least 1; 0 normalized to 1 | `ThreadPool::Options.idle_timeout_ms` |

### 2.3 Memory pool section `[memory_pool]`

| Key | Type | Default | Range / notes | Component |
| --- | --- | --- | --- | --- |
| `block_size` | integer | 4096 (`MEMORY_POOL_BLOCK_SIZE`) | Fixed at compile time; blocks larger than one block must not use the pool | `MemoryPool` |
| `preallocated_blocks` | integer | 1024 (`MEMORY_POOL_PREALLOCATED_BLOCK_COUNT`) | Rounded up to a group of 256 (`MEMORY_POOL_BLOCK_GROUP_SIZE`); capped by `max_blocks` | `MemoryPool::Options.preallocated_blocks` |
| `max_blocks` | integer | 65536 (`MEMORY_POOL_MAX_BLOCK_COUNT`) | Rounded down to a group of 256; hard capped at 65536 | `MemoryPool::Options.max_blocks` |

### 2.4 Log section `[log]`

| Key | Type | Default | Range / notes | Component |
| --- | --- | --- | --- | --- |
| `level` | string | `info` (`Level::INFO`) | `trace`, `debug`, `info`, `warn`, `error`, `fatal`, `off` | `AsyncLogger::set_level` |
| `file` | string | none (stderr sink) | Append path; opening fails with `LOG_SINK_OPEN_FAILED` and the previous sink stays active | `AsyncLogger::set_file` |
| `console` | bool | `false` | `true` writes to stderr; `false` follows the file sink choice | `AsyncLogger::set_console` |

### 2.5 Client section `[client]`

Sample file: `examples/client.ini`.

| Key | Type | Default | Range / notes | Component |
| --- | --- | --- | --- | --- |
| `host` | string | none (required) | Backend hostname or IPv4 address | `RpcChannel` / `ConnectionPool` |
| `port` | integer | none (required) | `uint16_t` TCP port | `RpcChannel` / `ConnectionPool` |
| `max_connections` | integer | 64 (`CLIENT_MAX_CONNECTION_PER_NODE`) | Per-node channel cap; 0 normalized to 1 | `ConnectionPoolOptions.max_connections` |
| `connect_timeout_ms` | integer | 1000 (`CLIENT_DEFAULT_CONNECT_TIMEOUT_MS`) | Connect deadline for a lazily opened channel | `ConnectionPoolOptions.connect_timeout_ms` |
| `request_timeout_ms` | integer | 3000 (`CLIENT_DEFAULT_REQUEST_TIMEOUT_MS`) | Per-call deadline; 0 normalized to default | `ConnectionPoolOptions.request_timeout_ms` |
| `idle_timeout_ms` | integer | 30000 (`CLIENT_CONNECTION_IDLE_TIMEOUT_MS`) | Channels idle past this are closed instead of reused | `ConnectionPoolOptions.idle_timeout_ms` |

### 2.6 HTTP server keep-alive (programmatic interface only)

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

### 3.1 Hot-updatable keys

| Key | Type | Allowed values / range | Component |
| --- | --- | --- | --- |
| `log.level` | string | `trace`, `debug`, `info`, `warn`, `error`, `fatal`, `off` | Logger level |
| `circuit_breaker.failure_threshold` | integer | 1..100000 | Circuit breaker failure threshold |
| `circuit_breaker.open_window_ms` | integer | 1..3600000 | Circuit breaker open window, ms |
| `rate_limiter.rate_per_second` | number | Greater than 0 and at most `1.0e9` | Token bucket refill rate |
| `rate_limiter.burst` | number | 1.0..`1.0e9` | Token bucket burst capacity |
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
- A valid change is stored in the admin snapshot; the only way a governed
  component actually adopts the new value is the registered change callback
  (`set_change_callback`). The base revision does not automatically push
  updated breaker / limiter / balancer settings onto existing instances.
- The admin endpoint has no built-in authentication or authorization; it is
  meant to be bound to `127.0.0.1`. See `docs/security.md` for the full
  threat model and known gaps.
