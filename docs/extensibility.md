# Extension SPI

This document defines tinyrpc's public extension contracts, or SPIs (service provider
interfaces). It builds on the stability tiers and API conventions in
[`public_api.md`](public_api.md) and the versioning rules in
[`release_policy.md`](release_policy.md).

An interface is an SPI only when it is explicitly listed here and its contract lives in a
public header. Being public, abstract or virtual does not by itself create an SPI
commitment. Everything under `internal/` or `detail/` is implementation detail and must not
be implemented or called against by an extension.

## 1. Common SPI rules

All SPIs in this document share these rules:

- **Source-level C++17 contract.** SPIs are implemented in the consumer's translation units
  and linked with tinyrpc. There is no runtime plug-in loading ABI and no binary ABI
  promise across compilers, standard libraries, build flags, feature macros or delivery
  modes; rebuild the extension and tinyrpc together. See
  [`public_api.md`](public_api.md#build-modes-feature-macros-and-packages).
- **Errors use `Expected`.** Failure is returned as `Expected<T>` with an `ErrorCode` (or
  as the documented result type of the interface). Do not use exceptions to cross an SPI
  boundary; implementations must not let exceptions escape callbacks or virtual methods.
  The RPC dispatch boundary contains and logs an exception that does escape a handler,
  interceptor link or completion hook and answers `INTERNAL_ERROR` through the call's
  normal terminal path, but that is the last line of defence rather than a licence: an
  extension that throws has already broken its contract.
- **No silent degradation.** If an optional capability is unavailable or a requested
  provider is not built in, report `NOT_SUPPORTED`, `INVALID_ARGUMENT` or a startup failure
  as specified below. Do not silently substitute plaintext, a different algorithm or a
  no-op policy.
- **Declare capabilities.** An SPI that has optional features or wire-visible behavior
  exposes them through the documented capability/feature mechanism (feature bits on the
  wire where applicable, or the interface's capability query) instead of making callers
  probe behavior.
- **Respect ownership, threading and shutdown.** Objects are owned according to the
  interface's documented ownership; callbacks run on the documented thread; close/stop
  operations are idempotent and must not outlive the objects they use.
- **Do not bypass the framework pipelines.** Protocol and policy extensions reuse the
  existing service registry, authorization, interceptor chain, limits, metrics, tracing
  and backpressure path rather than duplicating framing or auth decisions.

## 2. SPI inventory

| Area | Public contract | How it is supplied | Status |
| --- | --- | --- | --- |
| Transport | `tinyrpc::Transport` (`net/transport.hpp`) | `ConnectionManager::Options::transport_factory`, `RpcChannel::set_transport_factory`, HTTP/HTTP2/ProtocolMux server options | Shipped (`PlainTransport`, `TlsTransport`) |
| I/O backend | `Reactor`, `IoDriver`, `EventHandler` (`net/reactor.hpp`, `net/io_driver.hpp`) | Build-time `TINYRPC_IO_BACKEND` (`auto`, `epoll`, `kqueue`, `poll`, `winpoll`, `iocp`) | Shipped backends; compile-time seam, not a runtime plug-in |
| Compression | `codec::Compressor` (`codec/compression.hpp`), `compress::Provider` table (`compress/registry.hpp`) | Compile-time provider table plus runtime `CompressionOptions` | Shipped; compile-time extension |
| Discovery | `registry::Registry` (`registry/registry.hpp`), `Resolver` and `AsyncResolver::LookupFn` (`net/resolver.hpp`, `net/async_resolver.hpp`) | `RpcClient::set_registry`, `DnsRegistry::open(..., ResolveFn)` | Shipped; custom `Registry` implementations |
| Load balancing | `governance::LoadBalancer` and its strategies, `governance::BackendNode`, `governance::AttemptGuard` (`governance/load_balancer.hpp`) | `RpcClient::set_balancer` | Shipped; thread-safe to share, `pick()` runs under the table lock |
| Interceptors and retry | `Interceptor`, `InterceptorChain`, `CallContext`, `Next`; `RetryPolicy`, `RetryHooks`, `RetryBudget` (`rpc/interceptor.hpp`, `rpc/retry.hpp`) | `RpcChannel::set_interceptors`, `RpcServer::Options::interceptors`, client retry interceptor | Shipped |
| Observability sinks | `trace::Exporter`, `trace::Sampler` (`trace/exporter.hpp`, `trace/sampler.hpp`); `audit::Sink` (`audit/audit_log.hpp`) | `set_trace_pipeline`, server options, `make_audit_interceptor`, `audit::fan_out` | Shipped; admin audit implementation is #118 |
| IDL and streaming | `idl::Schema`, `idl::Descriptor` types, `idl::DynamicMessage`, `idl::MessageStream` (`idl/*.hpp`), `idlc` generated shape | Consumer code and generators generated from IDL/schema | Shipped |
| Protocol adapters | Protocol-neutral session contract; gRPC and Thrift adapter contracts | Adapter above `Transport`/session; exact wire/HTTP contract is defined in [http_protocol.md](http_protocol.md) and [wire_protocol.md](wire_protocol.md) | gRPC base shipped (`http2/grpc.hpp`, `rpc/grpc_bridge.hpp`); Thrift contract reserved, not shipped |
| TLS providers | `tls::Context`, `tls::Session` are public consumer/transport API | `TINYRPC_ENABLE_TLS=ON` builds both OpenSSL and mbedTLS; the `provider` key of `[tls]` selects at runtime | **Not an extension SPI**; OpenSSL and mbedTLS only |

## 3. Transport SPI

**Header:** `net/transport.hpp` (`tinyrpc::Transport`, `PlainTransport`).

A transport is the byte-stream seam one connection/channel talks to. It is owned by the
connection/channel and constructed from an owned socket descriptor (`FdGuard`). Supply it
through `ConnectionManager::Options::transport_factory`,
`RpcChannel::set_transport_factory`, or the corresponding server option
(`http/http_server.hpp`, `http2/server.hpp`, `http/protocol_mux.hpp`). The factory returns
`std::unique_ptr<Transport>`; returning null rejects the connection.

Contract:

- Never blocks and never throws. `read()` returns `> 0` bytes moved, `0` when nothing is
  available now, and `< 0` for a fatal stream error. `write()` returns the number of bytes
  accepted (`>= 0`); `0` means the transport cannot accept more right now.
- `write_scatter()` delivers parts in order and reports the total accepted. The default
  implementation writes each part sequentially; override it when the stream can gather
  parts in one operation.
- `pending_output()` reports bytes the transport still owes the socket while the caller's
  write backlog is empty (for example, a partially written TLS record).
- `last_status()` answers in the `IoStatus` vocabulary when the transport knows why it moved
  no bytes (`WOULD_BLOCK`, `PEER_CLOSED`, ...). `std::nullopt` means the socket's error code
  is the only source of truth, which is where `net::internal::classify` falls back; a
  transport that sets its status should also set the matching socket error, because older
  consumers still read it.
- `fd()` is the native handle the reactor watches for readiness. `negotiated_protocol()`
  reports the negotiated application protocol (for example, ALPN `h2`/`http/1.1`) or an
  empty view.
- `plaintext_ready()` is false while the transport still owes work before plaintext may flow
  (a TLS handshake; the default is true for a plain socket). `negotiated_protocol()` is only
  meaningful once it turns true, so a caller that is about to assume a protocol --
  `http2::Client` is the one in tree -- waits on this first.
- `fd()` and all read/write methods are called on the connection's I/O thread. Buffers are
  borrowed for the duration of the call; do not retain `BufferView`/`MutableBufferView`
  past return.
- A negative read/write result means the stream is broken; the connection closes and
  releases the transport. Destructors must release any resource without throwing.
- Move bytes through `net/socket.hpp`, not through the platform: `recv_socket()`,
  `send_socket()` and `send_scatter_socket()` already spell both ABIs, and
  `send_fin_before_close()` is what a destructor asks for a graceful close. A transport that
  writes its own `#if` around a socket call is what `scripts/check_socket_family.sh` rejects.

Reference implementations: `PlainTransport` and `tls::TlsTransport` (via
`tls::make_transport_factory`). Existing coverage: `tests/connection_test.cpp`,
`tests/tls_transport_test.cpp`, `tests/http_protocol_mux_test.cpp`.

## 4. I/O backend seam

**Headers:** `net/reactor.hpp` (`Reactor`, `EventHandler`, `EventMask`),
`net/io_driver.hpp` (`IoDriver`, `IoStatus`, `IoResult`).

The shipped backends are selected at build time with `TINYRPC_IO_BACKEND`:
`auto` selects the platform default; explicit values are `epoll`, `kqueue`, `poll`,
`winpoll` and `iocp`. The first three are POSIX file-descriptor builds, the last two are
Winsock builds; see `docs/cross_platform.md` for the ABI/event-model matrix. This is a
compile-time integration seam for the framework's I/O state machines,
not a runtime plug-in registry.

Contract:

- One reactor belongs to one I/O thread. `add()`, `modify()`, `remove()` and timer calls
  happen on that thread; `post()` and `stop()` are thread-safe and wake the loop.
- `EventHandler` callbacks run on the I/O thread and must not block. Returning `false`
  unregisters the descriptor; the handler must not delete itself from inside a callback,
  and the owner destroys it after unregistration.
- `IoDriver` is the seam between network state machines and readiness or completion
  backends. It returns one of the five `IoStatus` outcomes (`OK`, `WOULD_BLOCK`,
  `INTERRUPTED`, `PEER_CLOSED`, `FAILED`) in `IoResult` instead of leaking platform
  error constants. `read()`, `write()`, `write_scatter()` and `accept()` perform one
  non-blocking operation; `add()`/`modify()`/`remove()`, timers and `post()` follow the
  reactor contract above (`Reactor::stop()` is declared on `Reactor`).
- New backend work must preserve the existing single-thread ownership and completion
  semantics; it must not change connection/channel behavior in `Connection` or above.

Existing coverage: `tests/reactor_test.cpp`, `tests/io_driver_test.cpp`,
`tests/multi_reactor_test.cpp`, `tests/accept_dispatcher_test.cpp`.

## 5. Compression and codec seam

**Headers:** `codec/compression.hpp` (`codec::Compressor`),
`compress/registry.hpp` (`compress::Provider`, `providers()`, `available_providers()`,
`make_compressor()`), `compress/compression_options.hpp` (`CompressionOptions`).

`codec::Compressor` is the algorithm seam. The codec decides when a payload is compressed
and enforces the frame flag/threshold; the compressor decides how.

- `compress()` replaces `output` with a self-contained compressed block; an empty input
  returns `INVALID_ARGUMENT`.
- `decompress()` writes original bytes into `output` and refuses a block claiming more
  than `bound` bytes with `LIMIT_EXCEEDED`; malformed blocks return `MALFORMED_FRAME`.
  The bound is the receiver's, never the sender's.
- `feature()` returns the feature bit advertised in the connection PING; `0` means a
  local-only provider that must not be advertised on the wire.
- Implementations are shared as `std::shared_ptr<const Compressor>` across connections, so
  concurrent const calls must be safe. They must not throw.

Providers are a **compile-time table**, not self-registration: a static initializer in a
static library can be dropped by the linker, which would silently remove the provider.
Adding an algorithm is therefore a new source file in the compression component plus a row
in `compress::providers()`; `Provider` declares `name`, `feature`, `level_min`,
`level_max` and `create(int level)`. `make_compressor(name, level)` returns null for an
unknown name and does not clamp an out-of-range level. Runtime `CompressionOptions` only
selects among built-in providers and must fail at startup (`NOT_SUPPORTED` or
`INVALID_ARGUMENT`) rather than silently disabling compression.

Existing coverage: `tests/compression_test.cpp`, `tests/streaming_test.cpp`.

## 6. TLS boundary (not an extension SPI)

**Headers:** `net/tls/tls.hpp`, `net/tls/tls_options.hpp`,
`net/tls/tls_transport.hpp`, `net/tls/registry.hpp`.

`tls::Context`, `tls::Session`, `tls::Capabilities` and `tls::make_transport_factory()`
are public APIs for configuring and integrating TLS into transports/connections. They are
not a third-party TLS provider SPI:

- Supported providers are fixed to OpenSSL and mbedTLS. `TINYRPC_ENABLE_TLS` (on by
  default) builds both adapters and `TINYRPC_ENABLE_TLS=OFF` links neither; runtime
  configuration selects one through `TlsSettings::provider`, which
  `tinyrpc::tls::parse_tls_settings()` fills from the `[tls]` section of the startup
  INI (`openssl` by default).
- `include/tinyrpc/net/tls/internal/provider_abi.h` and
  `net/tls/internal/abi_adapter.hpp` are internal implementation ABI, not public headers.
  Adding a third-party TLS backend is not supported.
- A build without TLS, or a runtime configuration naming an unavailable provider, returns
  `NOT_SUPPORTED` or fails startup; it must not fall back to plaintext. Capabilities are
  queried through `tls::find_capabilities()` before certificates are loaded.
- `tls::Session` follows the same non-blocking/thread rules as `Transport`; its
  `peer_identity()`, `negotiated_alpn()` and `pending_output()` are consumed by the
  higher-level connection/protocol path.

Existing coverage: `tests/tls_test.cpp`, `tests/tls_transport_test.cpp`,
`tests/http_tls_test.cpp`.

## 7. Discovery SPI

**Headers:** `registry/registry.hpp` (`registry::Registry`, `Subscription`,
`RegistryDelta`, `BackendNodeSpec`), `net/resolver.hpp`, `net/async_resolver.hpp`.

A discovery implementation supplies backend snapshots and change notifications.

- `Registry::snapshot()` returns the current backend set and may perform I/O; it is a
  control-plane call and must never run on a reactor thread. `watch(OnDelta)` starts
  incremental updates and returns a RAII, move-only `Subscription`; destroying the
  subscription stops the watch, and callbacks must not outlive its stop.
- Deltas are delivered on the registry's own thread. A callback may only hand the delta
  to a bounded queue: it must not call into a client, a balancer or a reactor. A delta
  must describe only effective changes.
- `RpcClient::set_registry(std::unique_ptr<registry::Registry>)` takes ownership and
  applies the initial snapshot before the first call. Subsequent deltas are queued and
  applied on the application thread through `RpcClient::apply_registry_deltas()`; a
  registry callback must not run on a reactor thread or block on a lookup.
- `Resolver::resolve()` uses a bounded positive/negative cache and must run on a caller
  thread. `Resolver::resolve_once()` is the uncached lookup. On a thread that promised not
  to block, resolution returns `WOULD_BLOCK` instead of stalling an event loop.
- `AsyncResolver::LookupFn` is the injectable lookup function for a worker thread; it
  must return the whole `EndpointSet` and preserve the same error vocabulary. The
  `DnsRegistry::ResolveFn` seam has the same shape for discovery-time DNS lookups.

Shipped implementations: `StaticRegistry`, `FileRegistry`, `DnsRegistry`. Existing
coverage: `tests/registry_test.cpp`, `tests/dns_registry_test.cpp`,
`tests/resolver_test.cpp`, `tests/rpc_discovery_test.cpp`.

## 8. Load balancing SPI

**Header:** `governance/load_balancer.hpp` (`LoadBalancer`, `BackendNode`,
`HealthPolicy`, `ZonePolicy`).

A strategy supplies selection only; health feedback, zone filtering and node lifetime stay
in the base class.

- `name()` is a stable diagnostic identifier. `pick(candidates, now_ms)` returns an index
  into the non-empty candidate vector; `pick_with_key(...)` adds routing-key placement and
  defaults to `pick(...)` for strategies that do not use a key. Returning an out-of-range
  index is a strategy bug; `select()` wraps modulo candidate size defensively, but
  implementations must stay in range.
- The base class filters unavailable nodes and applies `ZonePolicy` before `pick`; it
  calls `report_success`, `report_failure` and `report_latency` after attempts. A strategy
  must not retain candidate pointers after return. `BackendNode` objects stay alive until
  the balancer is destroyed; `retire()` marks draining nodes without freeing them.
- `RpcClient::set_balancer(std::unique_ptr<LoadBalancer>)` is valid only before the first
  `add_node()`, because the facade's pool table points at the balancer's nodes. A custom
  balancer must keep the same `HealthPolicy` semantics and ignore routing keys unless it
  implements keyed placement.

Built-ins: round-robin, random, weighted round-robin, P2C and consistent hash. Existing
coverage: `tests/load_balancer_test.cpp`, `tests/rpc_client_test.cpp`,
`tests/option_bounds_test.cpp`.

## 9. Interceptor and retry SPI

**Headers:** `rpc/interceptor.hpp` (`CallContext`, `Next`, `Interceptor`,
`InterceptorChain`, auth/audit/limit/authorization helpers), `rpc/retry.hpp`
(`RetryPolicy`, `RetryHooks`, `RetryBudget`, `make_retry_interceptor`).

An interceptor observes or short-circuits one call.

- `Interceptor` has signature
  `Expected<Buffer>(CallContext&, const Next&)`. It may modify `CallContext::metadata` or
  per-call `attributes`, call `next()` and pass the result, or return an error/response
  without calling `next()` (short-circuit). `attributes` never travels on the wire.
- Chain order is insertion order: the first added link runs outermost. A link must not
  retain references to `CallContext`, the request view or `Next` after returning; it must
  propagate errors unchanged unless it is explicitly a policy link that transforms them,
  and must not throw.
- A link that must hold a resource for the whole call does not release it when `next()`
  returns: it registers `CallContext::on_complete(...)` instead, and the server runs that
  hook once at the call's terminal state — the handler's answer, a refusal, a cancel, a
  peer close, a `shutdown(grace)` retirement or the deadline. `deferred_completion()` is
  true while `InterceptorChain::invoke_deferred()` is running links for such a call.
  Hooks observe the final `Expected<Buffer>` and must not change it; a hook that throws is
  logged and the remaining hooks still run. `make_limit_interceptor` is the reference
  composition — its slot is taken on admission and returned by its completion hook, which
  is what keeps a slot from leaking when the call ends without the handler's answer. See
  [`rpc_usage.md`](rpc_usage.md#handler-exceptions-and-call-lifecycle).
- A retrying link may call `next()` again only under its documented repeatability policy:
  `make_retry_interceptor` repeats only when the call carries an idempotency key/metadata
  marker, uses `RetryHooks` (`BackoffSource`/`Sleeper`) for timing and asks
  `RetryBudget` for a token before each retry. A channel-level retry repeats on the same
  channel, and the repeated attempt redials the transport the failure dropped — connecting
  is part of an attempt, so a peer that hung up does not end a repeatable call. Rerunning
  *node selection* is the one thing it cannot do, because selection needs the client's
  pools, and that is what `RpcClient` does: `RpcClientOptions::retry` is the same
  `RetryPolicy`, the loop sits around the whole governance path so a repeat lands on the
  next node, and the decision to repeat at all is stricter than the link's -- a failure
  after the frame was written needs `repeatable` or a key, while one that never left the
  process needs neither.
- `RpcChannel::set_interceptors(InterceptorChain)` and
  `RpcServer::Options::interceptors` install the chain. The same policy factories
  (`make_auth_interceptor`, `make_audit_interceptor`, `make_limit_interceptor`,
  `make_authorization_interceptor`, `make_retry_interceptor`) are the reference
  compositions.

Existing coverage: `tests/interceptor_test.cpp`, `tests/authorization_test.cpp`,
`tests/resilience_test.cpp`, `tests/retry_budget_test.cpp`.

## 10. Observability sinks

### Tracing

**Headers:** `trace/exporter.hpp`, `trace/sampler.hpp`, `trace/span.hpp`,
`trace/batch_exporter.hpp`.

- `trace::Sampler::should_sample(trace_id)` is a pure, deterministic decision for a trace
  id; all hops of one trace agree without a wire flag.
- `trace::Exporter::export_span(span)` is called on the reactor thread that finished the
  request and **must not block or throw**. Implementations that need buffering/network I/O
  compose with `BatchExporter` (or run their own worker); `export_batch(spans)` is called
  off the reactor by `BatchExporter` and may block.
- `BatchExporter` owns a bounded queue; overflow drops spans and increments a counter
  rather than blocking a reactor. Its destructor drains what it accepted and joins its
  worker. A sink is held by `std::shared_ptr`; it must be safe for calls from the
  batching thread and must handle shutdown.
- Install pipelines with `RpcChannel::set_trace_pipeline`,
  `RpcClient::set_trace_pipeline` or server options. Span fields are defined by
  `SpanRecord`; metric/span names are covered by `release_policy.md`.

Existing coverage: `tests/trace_test.cpp`, `tests/batch_exporter_test.cpp`,
`tests/otlp_exporter_test.cpp`, `tests/trace_config_test.cpp`,
`tests/trace_exporter_label_test.cpp`.

### Audit

**Header:** `audit/audit_log.hpp` (`audit::Record`, `audit::Sink`, `audit::fan_out`,
`RingLog`, `RotatingFile`).

- An audit sink has signature `void(const Record&)`: it is a recorder, never a policy, and
  cannot change a call result. Exceptions must not escape; implementations must be safe
  for the thread on which the audit interceptor invokes them and should avoid blocking
  request threads.
- `Record` fields (`service`, `method`, `caller`, `role`, `token_id`, `peer`,
  `config_version`, `scope`, `detail`, `connection_id`, `request_id`, `outcome`) and
  `AUDIT_RECORD_MAX_TEXT` bounds are the record schema.
  `fan_out` forwards to multiple sinks (`fan_out({a, b})`); `RingLog`,
  `RotatingFile` and `AsyncFileSink` are shipped sinks, and the last one is the
  durable copy with a `Durability` policy.
- The audit interceptor is installed like any other interceptor
  (`make_audit_interceptor`). Admin-plane throttling, the CSRF guard, token validity
  windows and the durable file sink landed in #118, but they are the admin plane's own
  machinery rather than part of this sink contract: a sink still only ever sees a
  `Record`.

Existing coverage: `tests/audit_log_test.cpp`, `tests/interceptor_test.cpp`,
`tests/authorization_test.cpp`.

### Metrics

**Headers:** `metrics/registry.hpp`, `metrics/exemplar.hpp`, `metrics/otlp_pusher.hpp`.

`metrics::Registry` is the public metric registration/snapshot API; hard-coded
metric/label keys are covered by the release policy. `OtlpMetricsExporter::push()` performs
one push and `OtlpMetricsPusher` runs it on a background thread with a bounded/shutdown
pattern; do not call blocking pushes from a reactor thread. The OTLP payload is a built-in
formatter, not a general plug-in registry in this release.

Existing coverage: `tests/metrics_registry_test.cpp`, `tests/otlp_metrics_test.cpp`,
`tests/metrics_exemplar_test.cpp`.

## 11. IDL, generators and streaming

**Headers:** `idl/descriptor.hpp`, `idl/schema.hpp`, `idl/dynamic_message.hpp`,
`idl/binary_codec.hpp`, `idl/parser.hpp`, `idl/loader.hpp`, `idl/message_stream.hpp`.

- `Schema`, `Descriptor`/`MessageDescriptor`/`ServiceDescriptor` and
  `DynamicMessage` are the public schema/descriptor model. A generator for another
  language or runtime consumes this model (or IDL text via the parser) and emits code for
  its own runtime; it must not depend on tinyrpc C++ internal namespaces or ABI.
- `idl::MessageStream` is the bidirectional streaming contract (`recv`, `send`, `finish`,
  `fail`) implemented by server/client stream handles. An adapter that exposes streaming
  must map its frame/flow-control lifecycle onto this contract rather than inventing a
  parallel callback path.
- `idlc` output shape (`<Service>Client`, `<Service>`, `<Service>Dispatcher`) and IDL
  wire encoding are compatibility-covered by `release_policy.md` and `codec_spec.md`.
  Multi-language IDL mapping and shared conformance fixtures are specified with the wire
  protocol contract; see [wire_protocol.md](wire_protocol.md) and the fixture work that
  follows.

Existing coverage: `tests/idl_parser_test.cpp`, `tests/idl_codec_test.cpp`,
`tests/idl_generator_test.cpp`, `tests/idl_generated_compile_test.cpp`,
`tests/idl_stream_test.cpp`, `tests/idl_stream_generated_test.cpp`.

## 12. Protocol adapters and interoperability (gRPC / Thrift)

Protocol adapters are a planned public extension area. The neutral HTTP/session contract
and exact wire details are specified in [http_protocol.md](http_protocol.md) and
[wire_protocol.md](wire_protocol.md); this section fixes the boundary an adapter must honor so gRPC,
Thrift and future protocols share one framework pipeline.

### Adapter contract

- An adapter sits above `Transport`/connection/session handling and translates its
  protocol frames into a protocol-neutral request/response/stream model: method/target,
  ordered headers/metadata, status, body/stream chunks, trailers, deadline/cancellation,
  peer/TLS identity and configurable limits.
- It must reuse the existing service registry, authorization and interceptor chain,
  rate/identity/peer limiters, metrics, tracing, audit and backpressure behavior. It must
  not duplicate framing, authentication or shutdown logic, and must not expose internal
  implementation types in its public contract.
- Protocol selection happens through listener configuration, `ProtocolMux`/ALPN/HTTP
  Upgrade, or a dedicated port where the protocol has no negotiation mechanism. Do not
  assume every adapter is HTTP-only.
- An adapter exposes its capabilities/version through the documented handshake or
  capability query and maps failures to `ErrorCode`/protocol status explicitly. A peer
  using an unsupported profile fails predictably rather than being parsed as a different
  protocol.
- Adapter state follows the same lifetime rules as `Transport`: callbacks run on the
  documented thread, no exceptions cross boundaries, close/cancel is idempotent, and
  message/header/stream limits are bounded.

### gRPC interoperability

The existing gRPC building blocks are `include/tinyrpc/http2/grpc.hpp`
(`GrpcStatus`, five-byte message prefix, `GrpcRequest`/`GrpcReply`, Trailers-Only
headers) and `include/tinyrpc/rpc/grpc_bridge.hpp` (`GrpcBridge`, mapping
`authorization: Bearer` to `FrameMetadata::auth_token`, carrying the caller's other headers as
`rpc::PeerMetadata` and the call's own reply headers as `rpc::ReplyMetadata`
(`include/tinyrpc/rpc/peer_metadata.hpp`), mapping `ErrorCode` to gRPC status
and invoking the existing RPC server path). They establish the HTTP/2 + gRPC wire surface
without changing the framework's service pipeline.

A complete gRPC adapter must cover HTTP/2 (`h2` over TLS via ALPN, and h2c where
configured), unary and streaming calls, request/response metadata, `grpc-timeout`,
cancellation, `grpc-status`/`grpc-message` trailing headers, rich status
(`grpc-status-details-bin`), health checking (`grpc.health.v1.Health`), reflection, compression
and flow control.
It must be interoperable with standard peers such as grpc-go and `grpcurl`; the exact
HTTP/2/header/status rules belong to [http_protocol.md](http_protocol.md), and shared conformance
fixtures will exercise both directions. Existing coverage:
`tests/http2_grpc_test.cpp`, `tests/grpc_compression_test.cpp`, `tests/grpc_metadata_test.cpp`,
`tests/grpc_status_details_test.cpp`, `tests/grpc_wellknown_test.cpp`, `tests/base64_test.cpp`,
`tests/http2_conformance_test.cpp`, `tests/http2_client_test.cpp`, `tests/http2_server_test.cpp`.

### Thrift interoperability (reserved contract, not yet shipped)

Thrift is a reserved protocol-adapter contract in this release, not an implemented
runtime feature. An adapter added later must fit the same boundary above rather than
creating a separate server stack:

- map Thrift IDL/schema to the public `idl` descriptor model (or a generated mapping)
  and define method/sequence-id, struct/field encoding, exception/status conversion and
  message-size limits for the supported profile;
- define the supported wire/transport variants explicitly (for example binary/compact
  protocol, framed transport, TLS, and optional HTTP/THeader carriage where implemented),
  rather than silently accepting an unknown profile;
- preserve the framework's service registration, interceptors, auth/limits, metrics,
  tracing and backpressure; timeouts, cancellation, connection reuse and half-close follow
  the same lifecycle rules as other adapters;
- multi-language Thrift peers interoperate through the Thrift wire contract and shared
  fixtures, never through tinyrpc C++ ABI. Unsupported Thrift profiles must fail
  predictably.

The wire details for both gRPC and Thrift are in
[http_protocol.md](http_protocol.md) and [wire_protocol.md](wire_protocol.md); shared
fixtures are added in the conformance-fixture commit.

## 13. Integration recipes

1. **Custom transport:** implement `Transport` over an owned `FdGuard` (non-blocking,
   no-throw, correct `pending_output`/`write_scatter`), return it from a factory, and
   assign the factory before starting the server/channel. Reuse `TlsTransport`/
   `make_transport_factory` when TLS is involved; do not add a TLS provider.
2. **Custom discovery or resolver:** implement `registry::Registry` (`snapshot` +
   `watch`/`Subscription`) and pass it to `RpcClient::set_registry()`, or supply an
   `AsyncResolver::LookupFn` for DNS-style lookups. Apply deltas on the caller thread.
3. **Custom load balancer:** subclass `governance::LoadBalancer`, implement `name()` and
   `pick()`/optional `pick_with_key()`, and call `RpcClient::set_balancer()` before the
   first backend is added. `pick()` runs with the balancer's table mutex held, so it must
   not call `select()`/`add_node()`/`retire()`/`node_at()` on the same balancer (the mutex
   is not recursive) and must not block; the candidates it is handed are the whole input.
   The node table and the strategy state are therefore safe to share between threads
   without a second lock. A strategy that counts attempts must close each one exactly
   once — `report_success()`, `report_failure()`, `report_abandoned()` or an
   `AttemptGuard` — or a node looks busy forever after one refused call.
4. **Custom policy:** build an `Interceptor` (or use the existing auth/audit/limit/retry/
   authorization factories), keep per-call state in `CallContext`, and install an
   `InterceptorChain` on the channel/server.
5. **Custom compression:** implement `codec::Compressor` (self-contained block, receiver
   bound, stable `feature()`), add it to the compile-time `compress::Provider` table and
   select it through `CompressionOptions`; do not rely on static self-registration.
6. **Observability:** implement `trace::Exporter` (non-blocking `export_span`, optionally
   blocking/batched `export_batch`) or an `audit::Sink` (`void(const Record&)`), attach via
   the documented pipeline, and keep blocking I/O off reactor threads.
7. **Protocol adapter:** implement the neutral session contract from
   [http_protocol.md](http_protocol.md) and [wire_protocol.md](wire_protocol.md),
   translate into the existing service
   registry/interceptor/limits/metrics path, and add shared conformance fixtures. Start
   with gRPC profile completeness; add Thrift profiles only when the supported
   wire/transport subset is explicitly documented and tested.

## 14. Contributor checklist for new SPIs

- Put the public declaration in a header marked `public` in `cmake/headers.txt`, include it
  from `tinyrpc/tinyrpc.hpp`, and never depend on `internal/` or `detail/` types in the
  signature.
- Document the interface in this file: registration/injection point, ownership, thread and
  callback rules, failure/capability semantics, shutdown behavior and a test or compile
  check.
- Add or extend a test that exercises the contract and the unsupported/error path; use the
  shared fixtures when wire behavior is involved.
- Update `docs/public_api.md` if a new stability tier or public convention changes, and
  follow `release_policy.md` for any public API or wire change.
- Do not add a third-party TLS provider: TLS backends remain OpenSSL and mbedTLS only.