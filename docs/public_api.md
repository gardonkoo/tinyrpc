# Public API

This document defines the consumer-facing surface of tinyrpc: the recommended include
entry point, the header and namespace boundary around non-public code, the API conventions
consumers can rely on, and the compatibility rules that apply to each tier. Version
numbers and release mechanics stay in [`release_policy.md`](release_policy.md); this
document is the contract that policy refers to.

## 1. Entry point and the header boundary

The single recommended entry point is:

```cpp
#include <tinyrpc/tinyrpc.hpp>
```

`include/tinyrpc/tinyrpc.hpp` includes every public header and no internal header.
Consumers that need a narrower compile-time footprint may include an individual public
header, but the umbrella is the stable front door and the set of headers it exposes is
the public surface.

[`cmake/headers.txt`](../cmake/headers.txt) is the single source of truth for what is
public and what is internal. Installation, standalone-header checks and packaging tests
all read that manifest. The rules enforced by CMake configure,
`scripts/check_headers_manifest.sh`, `scripts/check_packaging_metadata.sh` and
`scripts/check_headers.sh` are:

- a `public` header must not live under an `internal/` or `detail/` directory;
- an `internal` header must live under an `internal/` or `detail/` directory;
- every header under `include/tinyrpc/` must appear in the manifest;
- `tinyrpc/tinyrpc.hpp` must directly include every other public header and no internal
  header.

No new non-public header may be added directly under a module root.

### Stability tiers

| Tier | Where it lives | What it promises |
| --- | --- | --- |
| Facade API | The entry points and value types documented in section 2, plus `tinyrpc/tinyrpc.hpp` | Stable consumer surface covered by `release_policy.md` |
| Module public API | Other headers marked `public` in `cmake/headers.txt` | Stable module-level API covered by the same policy; intended for advanced/component use |
| Extension SPI | Public interfaces explicitly designated as SPI in their header and listed in [docs/extensibility.md](extensibility.md) | Stable contract with explicit lifecycle, threading and capability rules; not every abstract class is an SPI |
| Internal / detail | Headers marked `internal` in `cmake/headers.txt`, under `internal/` or `detail/` | No API or ABI stability; installed only because public templates and header-only mode need them |

An internal header being installed is not an invitation to include it directly. Internal
headers may be moved, renamed, split or changed in a `PATCH` release. Public headers may
include them transitively, but consumer code must not.

## 2. Facade and module map

The facade is the surface most applications should use. The module public headers are
grouped by concern and may be included individually when an application needs a lower
level building block.

| Area | Representative public headers | Role |
| --- | --- | --- |
| Core | `tinyrpc.hpp`, `constants.hpp`, `error_code.hpp`, `expected.hpp`, `version.hpp` | Umbrella, limits, result/error vocabulary and version |
| RPC | `rpc/rpc_server.hpp`, `rpc/rpc_client.hpp`, `rpc/rpc_channel.hpp`, `rpc/connection_pool.hpp`, `rpc/interceptor.hpp`, `rpc/retry.hpp`, `rpc/reflection.hpp`, `rpc/grpc_bridge.hpp`, `rpc/authorization.hpp`, `rpc/idempotency.hpp`, `rpc/identity_limit.hpp`, `rpc/peer_limit.hpp` | Server/client facades, channels, governance integration, interception, retry and authorization helpers |
| HTTP/1 | `http/http_message.hpp`, `http/http_server.hpp`, `http/http_client.hpp`, `http/admin_server.hpp`, `http/protocol_mux.hpp` | Bounded HTTP/1.x messages, servers, client and protocol selection |
| HTTP/2 and gRPC | `http2/server.hpp`, `http2/client.hpp`, `http2/grpc.hpp`, `http2/grpc_encoding.hpp` | HTTP/2 server/client and gRPC-facing bridge |
| Transport and I/O | `net/transport.hpp`, `net/io_driver.hpp`, `net/reactor.hpp`, `net/default_reactor.hpp`, `net/socket.hpp`, `net/socket_handle.hpp`, `net/async_dial.hpp`, `net/connection.hpp`, `net/connection_manager.hpp`, `net/resolver.hpp`, `net/async_resolver.hpp` | Stream seam, I/O driver and reactor contracts, sockets, connections and name resolution |
| TLS | `net/tls/tls.hpp`, `net/tls/tls_options.hpp`, `net/tls/config.hpp`, `net/tls/assembly.hpp`, `net/tls/handle.hpp`, `net/tls/resolve.hpp`, `net/tls/session_store.hpp`, `net/tls/reloader.hpp`, `net/tls/tls_transport.hpp`, `net/tls/registry.hpp` | TLS context/session API, options, the assembly a listener or dial installs, session material and its store, reloading, transport adapter and backend registry |
| Codec and compression | `codec/frame.hpp`, `codec/compression.hpp`, `compress/compression_options.hpp`, `compress/registry.hpp` | Framing, payload compression interface, options and codec registry |
| Governance | `governance/circuit_breaker.hpp`, `governance/rate_limiter.hpp`, `governance/load_balancer.hpp`, `governance/peer_limiter.hpp`, `governance/identity_limiter.hpp` | Health isolation, load balancing and traffic limits |
| Discovery | `registry/registry.hpp` | Service registry and discovery subscription contract |
| IDL | `idl/schema.hpp`, `idl/descriptor.hpp`, `idl/parser.hpp`, `idl/loader.hpp`, `idl/binary_codec.hpp`, `idl/dynamic_message.hpp`, `idl/message_stream.hpp`, `idl/field_type.hpp` | Schema model, parsing/loading, descriptor-driven encoding and streaming |
| Observability | `metrics/registry.hpp`, `metrics/exemplar.hpp`, `metrics/otlp_pusher.hpp`, `trace/span.hpp`, `trace/sampler.hpp`, `trace/exporter.hpp`, `trace/batch_exporter.hpp`, `trace/otlp_exporter.hpp`, `trace/config.hpp`, `audit/audit_log.hpp` | Metrics, tracing pipeline and audit records/sinks |
| Runtime utilities | `config/ini.hpp`, `config/json.hpp`, `log/logger.hpp`, `log/rotating_file_sink.hpp`, `concurrency/thread_pool.hpp`, `timer/timer_wheel.hpp`, `util/buffer.hpp`, `util/buffer_view.hpp`, `util/fd_guard.hpp` | Configuration, logging, pools, timers, buffers and RAII helpers |

TLS support is fixed to the two bundled adapters: OpenSSL and mbedTLS. With
`TINYRPC_ENABLE_TLS=ON` (the default) both adapters are built and linked, and runtime
configuration (`TlsSettings::provider`, normally resolved from the `[tls]` section of the
startup INI, default `openssl`) selects which one a context uses; `TINYRPC_ENABLE_TLS=OFF` links
neither. There is no compile-time backend selector.
`include/tinyrpc/net/tls/internal/provider_abi.h` is an internal C ABI between the
framework and those adapters, not a public SPI for third-party TLS backends.

Session resumption is configured and observed through the public headers above, not through a
separate mechanism: `tls::Assembly` holds the client store and answers `session_reuse` /
`session_ticket_key` through its context's `capabilities()`, and `SessionStore::publish_to`
(wired from `AdminServer::set_metrics_refresher`) puts
`tinyrpc_tls_session_handshakes_total{result}`, `tinyrpc_tls_session_cache_events_total{event}`
and `tinyrpc_tls_session_cache_entries` on the same `/metrics` plane as
`tinyrpc_tls_reload_total`.

## 3. Directory and namespace boundary

Public declarations keep their public namespaces (`tinyrpc`, `tinyrpc::net`,
`tinyrpc::http`, `tinyrpc::http2`, `tinyrpc::tls`, `tinyrpc::codec`,
`tinyrpc::idl` and the other documented module namespaces). Do not move a public
declaration into `internal` or `detail`: that would break the public API even when the
implementation behind it is private.

Non-public code follows the directory and namespace split below:

| Kind | Directory | Namespace |
| --- | --- | --- |
| Module plumbing and implementation | `include/tinyrpc/<module>/internal/` | `tinyrpc::<module>::internal` |
| Header-only or template implementation fragment | `include/tinyrpc/<module>/detail/` or `include/tinyrpc/detail/` | `tinyrpc::<module>::detail` or `tinyrpc::detail` |
| Cross-module utility detail | `include/tinyrpc/util/detail/` | `tinyrpc::util::detail` |

The split between `internal` and `detail` is intentional: `internal` is compiled or
plumbing code, while `detail` is inline/template/header-only implementation detail.
Existing public aliases and types whose declarations are exposed through public
signatures remain in their public namespaces even if their implementation lives in an
internal header; examples include `tinyrpc::DefaultReactor`,
`tinyrpc::log::LogQueue`, `tinyrpc::http2::Setting`, `tinyrpc::http2::HeaderField`
and `tinyrpc::governance::ConfigApplier`.

Every manifest header is installed because the compiled-core and header-only delivery
modes both need it. Internal/detail files are not a second supported public surface and
carry no source or binary compatibility promise.

## 4. API conventions

These are the conventions a consumer can expect across the public surface. Detailed
architecture and limit numbers live in [`design.md`](design.md),
[`compiled_core.md`](compiled_core.md), [`config_spec.md`](config_spec.md) and
[`security.md`](security.md).

### Errors and status

- Framework failures use `Expected<T, ErrorCode>` (and `Expected<void, ErrorCode>`).
  `has_value()` / `operator bool` distinguish success from failure; `value()` on an error
  or `error()` on a success is a precondition violation and terminates the process.
  `make_ok()` and `make_error()` build the two sides explicitly.
- Business paths do not rely on exceptions, and one thrown by a handler or an interceptor
  cannot escape the dispatch boundary: it is contained, logged and answered as
  `INTERNAL_ERROR` (a stream gets a single `STREAM_END` with that status). Framework code
  also contains exceptions at the thread-pool task boundary and in completion hooks, and
  does not propagate them out of I/O callbacks. See
  [`rpc_usage.md`](rpc_usage.md#handler-exceptions-and-call-lifecycle).
- Wire status mapping is explicit: `RpcServer::status_for(ErrorCode)` converts an
  internal error to `RpcStatus` on the server, and `RpcChannel::check_status(RpcStatus)`
  converts it back on the client. Transport/protocol failures that leave a channel or
  stream unusable close it rather than silently reusing corrupted state.
- `ErrorCode` values and their `to_string(ErrorCode)` names are the stable programmatic
  error vocabulary; `ErrorCode` is `std::uint16_t`-based and grouped by domain.

### Ownership and lifetimes

- File descriptors and sockets are owned by move-only RAII guards (`FdGuard`,
  `SocketHandle`). `release()` gives up ownership; destruction closes the resource.
- Servers and managers own connections; callers own handles such as streams, pooled
  channel leases and memory-pool blocks for the lifetime documented on the type. A
  handle returned to a pool or closed is no longer usable by the caller.
- `Buffer` owns its bytes. `BufferView` and string views are non-owning, immutable byte
  ranges: a view stays valid only while its owning buffer is alive and unmodified.
  Decoded frame views borrow the caller's input buffer and must not outlive it.
- Asynchronous request contexts own the copied service/method/request data they need, so
  handlers may return after the connection's read buffer is reused.
- A future returned by `RpcChannel::call_async` owns its call, not its channel: it holds
  the channel's state weakly, so destroying the channel fails the calls still in flight
  (`CONNECTION_CLOSED`) and collecting those futures afterwards returns that error
  instead of reaching into a connection that is gone. An answer already read into the
  call before the channel went away is still delivered. A future destroyed without being
  collected cancels its call while the channel is still there to be told, and a call whose frame
  has not reached the wire yet is simply dropped: the channel writes nothing, so the peer never
  learns of a call the caller walked away from. With the channel gone, the one thing left to do is
  run that call's completion hooks, which it does from the state the future owns. The hooks an
  admission link registered therefore run once on every path, including all of these.
- A call settles exactly once, at its terminal state, whichever exit wins: the handler's
  answer, a refusal, a cancel, a peer close, a `shutdown(grace)` retirement or the
  deadline. Hooks, metrics, audit and limiter slots are released there, so a handler that
  returns later changes nothing the framework records.
- Callback and sink objects are borrowed or owned as documented by the accepting API;
  consumers must keep a registered callback/sink alive until the accepting object is
  destroyed or the callback is unregistered.

### Threading, callbacks and shutdown

- A reactor belongs to one I/O thread. Registration and modification calls happen on
  that thread; `post()` and `stop()` are the documented thread-safe entry points. Reactor
  callbacks run on the I/O thread and must not block for long.
- Server request handlers run on the configured reactor or worker pool according to the
  server options. A handler must not block the reactor or delete itself from inside a
  callback; shutdown is driven by `stop()` and destruction of the owning object after
  callbacks have drained.
- Close operations are idempotent. Stopping a server/channel stops accepting new work and
  releases its handles; in-flight streams or leases observe cancellation/peer-close
  through their documented result or status rather than a dangling reference.
- APIs that are documented as thread-safe may be called from any thread; APIs without
  that statement are single-threaded or externally synchronized as stated on the type.
- `governance::LoadBalancer` and its strategies are thread-safe as one shared object:
  `select()`, `add_node()`, `retire()`, `node_count()`, `node_at()`, `available_count()`
  and `set_zone_policy()` serialize on the balancer's own mutex, while
  `report_success()`, `report_failure()`, `report_latency()` and `report_abandoned()`
  move only node atomics and may run on any thread — including a thread other than the
  one that selected. `BackendNode` counters are atomic, `zone()` returns a copy, and a
  node is move-only. A custom strategy's `pick()` runs with that mutex held and must not
  call back into the balancer. `RpcChannel` is thread-safe as documented in
  [`multiplexing_and_interceptors.md`](multiplexing_and_interceptors.md). A facade's
  wiring — `set_balancer()`, `set_registry()`, `set_trace_pipeline()` and the options the
  constructor took — is configured before the first call, because those replace members a
  call reads, and swapping one under a running call is not a supported operation.

### Backpressure and limits

- Framing, buffers, connection counts, in-flight requests, thread-pool queues and
  logging have explicit upper bounds rather than unbounded growth. Exceeding
  a hard limit fails fast with `RESOURCE_EXHAUSTED` or a protocol-specific error.
- Numeric defaults and accepted ranges for configuration keys are specified in
  [`config_spec.md`](config_spec.md); hard protocol limits are documented in
  [`codec_spec.md`](codec_spec.md) and [`security.md`](security.md). Consumers must not
  rely on undocumented log text or internal container sizes.

### Build modes, feature macros and packages

- Public headers require C++17. The library supports two delivery modes:
  compiled-core (the default, linking `libtinyrpc.a`) and header-only
  (`TINYRPC_HEADER_ONLY=ON`). The two modes are mutually exclusive; do not compile a
  consumer with `TINYRPC_HEADER_ONLY` and also link the compiled archive.
- All translation units linked into one process must use the same delivery mode and
  matching feature options (`TINYRPC_ENABLE_COMPRESSION`, `TINYRPC_ENABLE_TLS`,
  `TINYRPC_IO_BACKEND`, `TINYRPC_ENABLE_REFLECTION` and the platform I/O selection).
  Mixing objects built with different feature sets is unsupported.
- CMake package consumers use `find_package(tinyrpc <version>)` and link the exported
  target `tinyrpc::tinyrpc`; optional components are `tinyrpc::compress` and
  `tinyrpc::tls`. A package that does not contain a component reports it as not found at
  configure time rather than silently substituting a different implementation. Conan and
  vcpkg expose the same `header-only`, `compression` and `tls` choices (all eight
  combinations), with compression and TLS on by default and header-only opt-in; a
  header-only package contains no `libtinyrpc.a` and exports an INTERFACE
  `tinyrpc::tinyrpc` target carrying `TINYRPC_HEADER_ONLY=1`.

## 5. Compatibility and versioning

[`release_policy.md`](release_policy.md) is the single source of truth for version
numbers, pre-1.0 and SemVer rules, deprecation windows, support lines and release
mechanics. The public-API-specific consequences are:

- **Source compatibility:** headers marked `public` follow the release policy for the
  current version line. Before `1.0.0`, a `MINOR` release may change behavior or remove
  a deprecated API with a changelog note and migration guidance; a `PATCH` release is
  limited to fixes and internal changes with the same public API and wire behavior.
- **Extension SPI:** an interface is covered as an extension SPI only when it is
  explicitly designated as SPI and its lifecycle, threading, capability and failure
  contract is documented. Being public, abstract or virtual does not by itself create an
  SPI commitment. The SPI specification is [docs/extensibility.md](extensibility.md); it
  lists the supported SPIs and the gRPC/Thrift protocol-adapter boundary.
- **No C++ binary ABI promise:** public source compatibility does not imply a stable
  C++ ABI across compilers, standard libraries, compiler flags, feature macros,
  compiled-core/header-only modes or releases. Rebuild consumers against the matching
  headers and archives. Internal/detail symbols and their mangled names may change in
  any release.
- **Wire protocol is versioned separately:** framework version numbers do not imply a
  wire-format change. `RPC_PROTOCOL_VERSION` and `RPC_FRAME_VERSION` in `constants.hpp`
  are the protocol versions; peers negotiate a version range and feature bits on
  connect. See [`codec_spec.md`](codec_spec.md), [`wire_protocol.md`](wire_protocol.md),
  [`http_protocol.md`](http_protocol.md) and
  [`multiplexing_and_interceptors.md`](multiplexing_and_interceptors.md).
- **Covered non-header contracts:** `idlc` flags and generated shapes, documented
  configuration keys and ranges, admin HTTP routes/payloads, metric and span names, and
  the CMake target/component contract are covered as described in
  [`release_policy.md`](release_policy.md). Internal implementation headers, test/bench/
  fuzz/example/script code and `tinyrpc::internal` / `tinyrpc::detail` namespaces are not.

### Change checklist for contributors

When changing the public surface:

1. Add or update the header in `cmake/headers.txt`, include it from `tinyrpc.hpp` and
   document it in the module map above (or in [docs/extensibility.md](extensibility.md)
   for a new SPI).
2. Keep non-public headers under `internal/` or `detail/` and in the corresponding
   namespace; never put a public header there.
3. Preserve public declarations exposed by existing signatures; if a public signature
   must change, follow the deprecation and changelog rules in `release_policy.md`.
4. Update the relevant protocol/configuration/security docs and tests in the same change
   so the promised contract and the enforced behavior stay aligned.