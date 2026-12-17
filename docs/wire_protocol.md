# Wire protocol and session contract

This document defines the wire-level protocol contract and the protocol-neutral session
model that protocol adapters (native tinyrpc, HTTP/1.x, HTTP/2/gRPC, and a reserved Thrift
profile) share. It is a specification of boundaries and behavior, not a claim that every
adapter is implemented yet; the current implementation snapshot and gap matrix are in
[`http_protocol.md`](http_protocol.md).

Related normative documents:

- [`codec_spec.md`](codec_spec.md) defines the byte layout of the native frame, message
  types, PING payload, metadata block and codec validation.
- [`multiplexing_and_interceptors.md`](multiplexing_and_interceptors.md) defines native
  protocol version 1 unary multiplexing, cancellation and the interceptor chain.
- [`design.md`](design.md) defines layering, threads, ownership and backpressure.
- [`public_api.md`](public_api.md) and [`release_policy.md`](release_policy.md) define
  public API tiers, versioning and compatibility rules.
- [`extensibility.md`](extensibility.md) defines the extension SPI boundary that protocol
  adapters must honor.

## 1. Layers and responsibilities

```
transport bytes
      |
      v
protocol adapter / session          (per connection or per stream)
      |
      v
request / response / stream model   (protocol-neutral)
      |
      v
tinyrpc service registry, auth, interceptors, limits, metrics/tracing/audit
```

- **Transport** moves bytes and owns the socket descriptor; it does not parse protocol
  frames ([`extensibility.md`](extensibility.md#3-transport-spi)).
- **Adapter/session** parses and emits wire bytes for one protocol, enforces protocol
  framing limits and exposes the normalized request/response/stream model below.
- **Service pipeline** is protocol-independent: service lookup, authorization,
  interceptors, retry/idempotency rules where applicable, identity/peer limiters, metrics,
  tracing and audit must be reused by every adapter. An adapter must not implement a
  second authentication or routing policy.

## 2. Native wire protocol contract (Protocol v1)

The native protocol is the tinyrpc framed protocol defined byte-for-byte in
[`codec_spec.md`](codec_spec.md). The contract here fixes the semantics around those
bytes that adapters and peers depend on:

- **Version and negotiation.** A connection starts with a PING carrying the sender's
  supported protocol version range and optional feature bits (`RPC_PROTOCOL_VERSION`,
  `RPC_PROTOCOL_VERSION_MIN`, `RPC_PROTOCOL_VERSION_MAX` in `constants.hpp`). The peer
  answers with its own range/features. A connection with no overlapping version is closed
  as unsupported; a peer must not silently assume version 1 behavior.
- **Frame version.** `RPC_FRAME_VERSION` is independent of the framework version and of
  `RPC_PROTOCOL_VERSION`. A frame with a wrong magic/version/reserved field or a size
  outside the documented bounds is a protocol error, and the connection is closed rather
  than resynchronized on a later byte.
- **Features.** Optional behavior (for example compression algorithms) is negotiated per
  connection through feature bits. A peer must not send a compressed payload unless the
  corresponding feature was mutually advertised; an unadvertised or unknown feature bit is
  ignored for negotiation or rejected where the codec defines a strict rule, never
  interpreted as plaintext.
- **Request correlation and multiplexing.** Requests carry a client-generated
  `request_id`; responses echo it. Multiple in-flight calls may share one connection.
  Cancellation, stream flow control and per-stream budgets follow Protocol v1 in
  [`multiplexing_and_interceptors.md`](multiplexing_and_interceptors.md) and the limits
  in `constants.hpp`; an adapter that supports simultaneous streams must preserve
  correlation and cancellation isolation.
- **Metadata.** Native metadata is bounded and validated as described in `codec_spec.md`.
  Metadata keys that are meaningful to the framework (auth token, trace id, idempotency
  key, deadline, caller identity) keep their defined meaning when mapped from another
  protocol. Unknown metadata is forwarded to the interceptor chain where the adapter's
  size budget allows and is never silently promoted to a trusted identity field.
- **Errors and status.** Native responses carry `RpcStatus`/`ErrorCode` as defined by
  `codec_spec.md` and `error_code.hpp`. Transport/protocol failures that make the stream
  or connection unusable close it; a later frame must not be processed as if the failure
  did not happen.
- **Compression.** Compressed payloads use the negotiated feature bit and codec rules;
  decompression is bounded by the receiver's limit. Unknown algorithms and malformed
  blocks fail the frame/connection according to `codec_spec.md`.

## 3. Protocol-neutral session model

Adapters translate their wire format into this model (the model is conceptual at this
stage; no new public C++ types are introduced by this document). Names below are
contract terms, not a requirement that every field exist verbatim in a header.

### 3.1 Session

A session represents one connection (or, for a connectionless profile, one request
exchange) and exposes:

- **Lifecycle:** created -> handshake/negotiation (if any) -> open -> draining/closing ->
  closed. Transitions are one-way; close/cancel is idempotent and must release transport,
  streams and timers without throwing.
- **Protocol identity:** protocol name/version/profile, negotiated capabilities/features,
  application protocol (ALPN result where used), and the peer's transport/TLS identity if
  available.
- **Resource limits:** maximum concurrent streams/requests, header and body sizes, chunk
  and trailer limits, in-flight caps, idle and deadline timeouts, and backpressure
  behavior. These are enforced before allocation where possible and mapped to the
  protocol's error vocabulary.
- **Threading:** byte I/O and protocol callbacks run on the connection/reactor thread and
  must not block. Control-plane work (DNS, discovery, blocking exports) belongs on the
  documented worker/application threads, never inside a reactor callback.

### 3.2 Request

A normalized request carries:

- **Target:** protocol method and target/path (for native RPC: service and method; for
  gRPC: `/package.Service/Method`; for HTTP: method token and request-target; for Thrift:
  service/method and sequence id). The adapter preserves the target needed to route and
  rejects malformed targets before dispatch.
- **Headers/metadata:** an ordered, bounded collection of name/value fields plus a clear
  distinction between protocol control fields and application metadata. Header names are
  matched case-insensitively where the protocol requires it; binary metadata is handled
  according to the protocol's encoding rules, never as an arbitrary identity claim.
- **Body or stream:** either a complete bounded message, a stream of chunks
  (`send`/`recv`/`finish`/`cancel` as supported), or no body. The model records whether
  the body is framed, complete, or still streaming and applies the protocol's bodyless
  rules.
- **Trailers:** a distinct trailer collection delivered only after the final body chunk;
  trailers are not merged into the initial headers unless the adapter explicitly
  documents the merge rule (see HTTP trailer restrictions in
  [`http_protocol.md`](http_protocol.md#244-trailers)).
- **Deadline and cancellation:** an absolute/relative deadline and a cancellation signal
  that propagate to the handler/stream and produce the protocol's deadline/cancel status.
  A deadline applies to the whole call including body streaming and must not be reset by
  individual reads.
- **Identity and attributes:** peer address, authenticated identity/scope (from the
  common auth path), trace/request ids and per-call interceptor attributes. These are
  supplied by the framework, not trusted from arbitrary peer headers.

### 3.3 Response and stream

- A response has a status (protocol-neutral mapping plus the native protocol status and
  optional message), headers, an optional body/stream and trailing metadata.
- Once response headers/status are sent, the status is committed; a later error cancels
  the stream/connection or sends protocol trailers where the protocol allows, and must
  never rewrite an already-sent HTTP status line.
- Streaming supports half-close where the protocol has it; cancellation/reset must be
  observable on both sides and must release flow-control windows and buffers. Flow
  control is end-to-end: a slow consumer must apply backpressure rather than growing
  memory without bound.
- Unsupported directions (for example a unary-only adapter receiving a bidirectional
  stream) fail with a deterministic unsupported/status error rather than hanging.

### 3.4 Mapping to the existing pipeline

For every normalized call the adapter must:

1. resolve the service/method through the existing service registry and return the
   framework's not-found/method-not-found error when absent;
2. run the existing authorization and interceptor chain, preserving ordering and
   short-circuit semantics (`extensibility.md#9-interceptor-and-retry-spi`);
3. apply the existing identity/peer/rate limiters and message/frame budgets;
4. record the existing metrics, trace spans and audit sinks for the call;
5. map the result back to the protocol status/header/trailer vocabulary.

## 4. Protocol selection and negotiation

- A listener chooses its protocol in one of the documented ways: dedicated listener
  configuration, [`ProtocolMux`](../include/tinyrpc/http/protocol_mux.hpp) on a shared
  HTTP socket, TLS ALPN (`h2` / `http/1.1`), HTTP Upgrade/h2c where enabled, or a
  protocol-specific handshake. The choice is made once per connection; bytes read while
  deciding are handed to the chosen parser without loss or reordering.
- If no configured protocol matches, or a peer requests an unsupported version/profile,
  the session fails explicitly (protocol error or close) and does not fall back to a
  different protocol parser by guessing.
- Plaintext h2c uses the HTTP/2 connection preface (`PRI `) where enabled; TLS uses ALPN.
  An HTTP/1.1-to-h2c upgrade is a separate opt-in feature and must not be assumed by
  clients or servers.
- Capabilities negotiated at the protocol layer (native PING feature bits, HTTP/2
  SETTINGS, gRPC content-type/compression flags) are recorded on the session and checked
  before use. A missing capability is an explicit error, not a silent downgrade.

## 5. Error and status mapping

Every adapter maps protocol failures into the stable `ErrorCode` vocabulary and back:

- Malformed input from the peer maps to a protocol-specific bad-request/protocol error
  (HTTP 400, HTTP/2 protocol/stream error, native `MALFORMED_FRAME`/protocol error,
  gRPC `InvalidArgument`/`Internal` as appropriate); a connection-level framing violation
  closes the connection.
- Size/resource/rate violations map to `LIMIT_EXCEEDED`/`RESOURCE_EXHAUSTED` and the
  corresponding HTTP 413/429/431 or gRPC `ResourceExhausted` status where the protocol
  has one.
- Timeouts map to `DEADLINE_EXCEEDED`/`CONNECTION_TIMEOUT` (gRPC
  `DeadlineExceeded`); cancellation maps to `RPC_CANCELLED`/gRPC `Cancelled`.
- Auth/permission failures map to `UNAUTHENTICATED`/`PERMISSION_DENIED` (HTTP 401/403,
  gRPC `Unauthenticated`/`PermissionDenied`).
- Unknown status codes received from a peer are preserved as the protocol's unknown
  status or mapped to `UNKNOWN`/`INTERNAL` without being treated as success.
- Error text sent to peers must be bounded and must not include credentials, internal
  paths or unbounded peer-controlled data.

The gRPC numeric status mapping is implemented by `grpc_status_from_error` in
`include/tinyrpc/http2/grpc.hpp`; HTTP status mappings and protocol-specific details are
defined in [`http_protocol.md`](http_protocol.md).

## 6. gRPC mapping requirements

gRPC is an HTTP/2 profile. A complete gRPC adapter must meet the HTTP/2 contract in
[`http_protocol.md`](http_protocol.md) plus:

- `:method` is `POST`; `:path` is `/package.Service/Method`; `content-type` starts with
  `application/grpc` (including `+proto`/`+json` suffixes only if a codec for them is
  actually configured); `te: trailers` is accepted/required per gRPC semantics.
- Message framing is the 5-byte gRPC prefix (1-byte compressed flag + 4-byte big-endian
  length) followed by the message bytes, bounded by `GRPC_MESSAGE_LIMIT`. A split or
  truncated prefix/message is an `InvalidArgument`/`ResourceExhausted` protocol failure,
  never a partially dispatched request.
- Status is delivered in trailing `grpc-status` and optional `grpc-message` headers; a
  call with no response message uses Trailers-Only headers. A non-OK status with a body
  is allowed only as defined by the gRPC protocol.
- `grpc-timeout` values use the gRPC units (`H`, `M`, `S`, `m`, `u`, `n`) and map to the
  call deadline; expiry maps to `DEADLINE_EXCEEDED`. Stream cancellation/reset maps to
  `CANCELLED`.
- Metadata maps to/from normalized headers; `authorization: Bearer` maps to the common
  auth token path (existing `GrpcBridge` behavior), and arbitrary peer headers do not
  become trusted identity without the auth interceptor.
- The shipped building blocks (`http2/grpc.hpp`, `rpc/grpc_bridge.hpp`) implement unary
  calls over HTTP/2 and map errors to gRPC status; streaming directions and full generic
  HTTP/2 method semantics are target features listed in the gap matrix, not claims about
  the current implementation.
- Interoperability is validated against standard peers (for example grpc-go and
  `grpcurl`) using the fixtures defined in section 8 and the HTTP/2 conformance tests.

## 7. Thrift mapping requirements (reserved)

Thrift is a reserved protocol-adapter contract in this release and is **not yet
implemented**. A future adapter must use the same session model and pipeline above rather
than adding a parallel server stack:

- Support an explicitly declared profile subset, at minimum a choice of protocol encoding
  (binary and/or compact) and transport framing (framed, or unframed where explicitly
  configured); TLS runs over the existing transport seam. Optional HTTP/THeader carriage
  is allowed only as a declared profile, not implicitly parsed.
- Map Thrift calls to service/method and sequence id in the normalized request, preserve
  Thrift message-type semantics (call/reply/exception/oneway), and map exceptions/status
  to the framework error vocabulary deterministically.
- Define timeouts (Thrift has no universal deadline header; the adapter's configured
  timeout is authoritative), cancellation/close behavior, max message size, collection/
  string limits and connection reuse/half-close using the same backpressure and lifecycle
  rules as native sessions.
- Reuse the same service registry, interceptors, authorization, limiters, metrics,
  tracing and audit paths as native/gRPC calls; peer identity and auth tokens follow the
  same trust rules.
- Unsupported Thrift profiles or versions fail explicitly with an adapter error; they
  must not be parsed as another profile or silently downgraded.

## 8. Versioning, compatibility and fixture contract

- `RPC_PROTOCOL_VERSION`/`RPC_FRAME_VERSION` cover native wire bytes;
  `docs/http_protocol.md` covers HTTP/gRPC/Thrift profile versions. Framework semver
  changes do not by themselves change wire behavior; any wire change follows
  [`release_policy.md`](release_policy.md).
- New optional capabilities are additive and negotiated (feature bits, HTTP/2 SETTINGS,
  gRPC headers/compression flags). Removing or changing existing field meaning requires
  a protocol version/profile change and a compatibility note.
- Internal headers/types and their layout are not a cross-language ABI; non-C++
  interoperability is through the IDL/wire contract and fixtures, not by linking or
  mirroring C++ internal structures.
- Shared, language-independent fixtures live in `tests/conformance/fixtures/`.
  `README.md` there defines the line format and operations; `native_v1.txt` records
  implemented v1 frame, PING, negotiation, window-credit and negative vectors;
  `grpc_framing.txt` records prefix/status/trailer vectors; `http1_baseline.txt` records
  the currently implemented HTTP/1 parser baseline. `tests/conformance_fixture_test.cpp`
  drives them through public headers only, and `tests/umbrella_consumer_test.cpp` checks
  that `<tinyrpc/tinyrpc.hpp>` alone reaches and links the public modules.
- Fixtures describe implemented behavior. Vectors for future methods, chunked framing,
  redirects, interim responses, Upgrade, HTTP/2 stream behaviors, gRPC streaming and the
  reserved Thrift profile are added in the issue that implements each capability; a
  fixture for unimplemented wire behavior is not committed in advance. Fixtures are
  shared across languages/tests and must not depend on tinyrpc internal namespaces.
