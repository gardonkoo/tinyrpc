# HTTP protocol and HTTP/session adapter contract

This document defines the HTTP/1.x, HTTP/2 and gRPC/Thrift adapter contract on top of the
session model in [`wire_protocol.md`](wire_protocol.md). It specifies the behavior that
HTTP servers, HTTP clients and protocol adapters must implement, and records the current
implementation snapshot separately in section 6. Section 6 is descriptive; sections 1-5
are the target contract.

Normative references are the HTTP semantics/syntax/messaging specifications (RFC 9110,
RFC 9112), HTTP/2 (RFC 9113), HPACK (RFC 7541) and the gRPC HTTP/2 protocol; `codec_spec.md`
continues to define the native tinyrpc frame format.

## 1. Scope and layering

- An HTTP endpoint is an adapter above `Transport` ([`extensibility.md`](extensibility.md#3-transport-spi)).
  Parsing, header/body limits, method/target validation and stream lifecycle belong to the
  HTTP layer; service dispatch, auth, interceptors, rate/peer limits, metrics, tracing and
  audit are the common pipeline and must not be reimplemented by the adapter.
- HTTP/1.x and HTTP/2 are different wire profiles of the same normalized session model.
  HTTP/1.x uses message framing and connection-oriented keep-alive; HTTP/2 uses streams and
  frames on a multiplexed connection. Both map into `wire_protocol.md` request/response/
  stream semantics.
- `ProtocolMux`/ALPN/HTTP Upgrade choose one profile per connection. A connection must not
  be silently parsed as a different profile after a failed negotiation.

## 2. HTTP/1.x message and connection contract

### 2.1 Versions and request line

- Support HTTP/1.1 and the HTTP/1.0 compatibility subset; an unsupported major/minor
  version or malformed `HTTP/x.y` token is a 400/505 protocol error, never silently
  treated as HTTP/1.1.
- Request line grammar is `method SP request-target SP HTTP-version CRLF`. Multiple
  leading/interior/trailing spaces not allowed by the grammar are rejected; `CRLF` is
  required and a bare `LF` is rejected.
- Supported request-target forms:
  - **origin-form** `/path[?query]` for normal requests;
  - **absolute-form** `scheme://authority/path[?query]` where a proxy/configured
    forward request is accepted (otherwise authority must not be trusted over `Host`);
  - **authority-form** `authority:port` only for `CONNECT`;
  - **asterisk-form** `*` only for `OPTIONS`.
  Other forms are 400. Path and query are preserved without normalizing `..` or decoding
  percent escapes at the parser layer; routing/security policy must handle traversal and
  encoded separators explicitly.
- `Host` is required exactly once in HTTP/1.1 (absent/duplicate -> 400); request-target
  authority and `Host` are checked consistently where absolute-form is allowed.
- Request-line and block limits are bounded and fail fast (currently
  `HTTP_MAX_REQUEST_LINE_LENGTH` and `HTTP_MAX_HEADER_SIZE` in `constants.hpp`); exceeding
  them returns 414/431 or 400 rather than buffering unbounded input.

### 2.2 HTTP method contract

**Token grammar.** A method is a case-sensitive HTTP `token = 1*tchar` as defined by
RFC 9110: ASCII letters/digits and ``!#$%&'*+-.^_`|~``. Empty methods, whitespace, control
characters, separators, non-ASCII bytes and CR/LF are rejected at parse time (400). The
method length is bounded by the request-line/header limit and an explicit method cap; an
overlong method is rejected, not truncated. Method comparison is exact and
case-sensitive: `get` is an extension token, not `GET`.

Standard method semantics and default framework behavior:

| Method | Safe | Idempotent | Request body | Default/route semantics |
| --- | --- | --- | --- | --- |
| `GET` | yes | yes | Framed if sent; no defined semantics by default | Retrieve representation; handlers may reject a body by policy |
| `HEAD` | yes | yes | Framed if sent | Same metadata as `GET`; response body must never be sent |
| `POST` | no | no | Yes | Create/process resource |
| `PUT` | no | yes | Yes | Replace resource |
| `DELETE` | no | yes | Allowed | Remove resource |
| `PATCH` | no | no | Yes | Partial update |
| `OPTIONS` | yes | yes | Typically none | Advertise `Allow`/capabilities; `OPTIONS *` applies to the server |
| `TRACE` | yes | yes | No | Disabled by default; never echo sensitive headers/credentials |
| `CONNECT` | no | no | No normal HTTP body | Tunnel mode only when explicitly configured; authority-form target |
| Extension token | no (unless declared) | no (unless declared) | According to route policy | Routed by exact token; app may declare safe/idempotent policy |

Routing and status rules:

- Route matching is on `(path, exact method)`. A known path with no handler for the
  requested method returns **405 Method Not Allowed** and a deterministic, deduplicated
  `Allow` header listing the methods enabled for that resource.
- A syntactically valid method that is globally unknown/unimplemented (not recognized by
  the server at all) returns **501 Not Implemented** when no route can handle it; a
  malformed method token returns **400 Bad Request**.
- `OPTIONS *` and resource `OPTIONS` return the allowed methods/capabilities when
  permitted by configuration. `Allow` is stable in ordering (canonical order) and only
  includes methods actually enabled for the resource.
- `HEAD` may be served by a `GET` route with the body suppressed; status and
  representation metadata remain those of the corresponding `GET` response, and neither
  `Content-Length` nor `Transfer-Encoding` may announce a body that is actually sent.
  If no `GET` route exists, normal 405/404 rules apply.
- `TRACE` and `CONNECT` are disabled unless explicitly enabled. Policy-disabled methods
  return 405 (or 501 where the method is not implemented at all); they never fall through
  to a generic handler. `CONNECT` takes authority-form targets, does not enter normal
  path routing, and requires an explicit tunnel handler and timeout/limit policy.
- Request body framing is independent of method (see 2.4): the parser frames a body when
  the message framing says one is present, except that responses to `HEAD`, 1xx, 204
  and 304 never carry a body. A route may reject an unexpected body with 400/413/415,
  but must not let leftover body bytes desynchronize the connection.
- Extension methods are retained by exact token and routed if registered; an unregistered
  extension method gets 405 on an existing path (the path exists) or 501/404 according
  to the routing table, never an implicit standard-method equivalence.

### 2.3 Header fields

- Field names are HTTP tokens and case-insensitive for comparison; values are trimmed of
  OWS according to RFC 9110 and validated against control-character/CRLF injection. A
  field line without a colon, an empty field name, or obsolete line folding (`obs-fold`)
  is rejected (400).
- `Content-Length`, `Transfer-Encoding`, `Host`, `Connection`, `Upgrade`, `Expect` and
  `Trailer` are protocol control fields with dedicated validation; duplicate
  `Content-Length` values must be identical decimal values or rejected, and conflicting
  framing headers are rejected.
- Header count, total header block size, each field-line size and trailer size are bounded
  (`HTTP_MAX_HEADER_COUNT`/`HTTP_MAX_HEADER_SIZE` are the current defaults; limits are
  enforced before allocation). Exceeding header limits returns 431 when the request is
  otherwise valid, or 400 for malformed input.
- Hop-by-hop fields (`Connection`, `Keep-Alive`, `Proxy-Connection`, `TE`, `Trailer`,
  `Transfer-Encoding`, `Upgrade`) are not blindly forwarded through a proxy/upgrade
  boundary; `Connection` always lists hop-by-hop names it controls.

### 2.4 Message body framing and chunked transfer coding

#### 2.4.1 Content-Length

- `Content-Length = 1*DIGIT` with no sign, decimal point, whitespace or other characters;
  value must fit the configured body limit. Leading zeros are permitted by the grammar but
  the numeric value must still be bounded.
- If multiple `Content-Length` fields are present, all values must be identical; otherwise
  the request/response is malformed (400).
- Body length is exactly the declared number of octets. A connection closing before that
  many octets is a truncated message (client: incomplete response; server: close after
  optional error only if no response has been sent), never a shorter successful body.
- `Content-Length` must not be combined with `Transfer-Encoding`; both present is a 400
  framing error, regardless of order.

#### 2.4.2 Transfer-Encoding and chunked grammar

- HTTP/1.1 request and response bodies support `Transfer-Encoding: chunked`; HTTP/1.0
  does not (reject `Transfer-Encoding` in an HTTP/1.0 message). HTTP/2 forbids
  `Transfer-Encoding` entirely and uses DATA frame lengths instead (section 3).
- `Transfer-Encoding` is a comma-separated list of case-insensitive transfer-coding
  names. The final coding must be `chunked`; `chunked` must appear exactly once; a
  request with `chunked` followed by another coding, duplicated `chunked`, an empty
  token, or any unknown/unsupported coding is rejected with 400 (or 501 only if the
  server explicitly implements a distinct unsupported-coding policy). Do not silently
  treat an unsupported coding as identity or chunked.
- `Transfer-Encoding` plus `Content-Length` is rejected (400).
- The chunked body grammar is:

```
chunked-body = *chunk last-chunk trailer-section CRLF
chunk        = chunk-size [ chunk-ext ] CRLF chunk-data CRLF
chunk-size   = 1*HEXDIG
chunk-ext    = *( BWS ";" BWS chunk-ext-name [ BWS "=" BWS chunk-ext-val ] )
last-chunk   = 1*"0" [ chunk-ext ] CRLF
chunk-data   = *OCTET     ; exactly chunk-size octets
trailer-section = *( field-line CRLF )
```

- `chunk-size` is hexadecimal (upper/lowercase accepted); empty, non-hex, or values that
  overflow the implementation's size type are malformed. Leading zeros are accepted but
  the numeric value is still checked against the single-chunk and total body limits before
  reading or allocating data.
- `chunk-ext` is syntactically validated and length-bounded, then ignored semantically;
  malformed extensions, control bytes or unterminated lines are rejected (400). Extensions
  must not be used as an alternate metadata channel and must not bypass header limits.
- `chunk-data` is exactly `chunk-size` octets followed by `CRLF`. A bare `LF`, missing
  trailing `CRLF`, extra bytes before `CRLF`, or premature connection close is malformed.
- The terminating `last-chunk` is `1*"0"` (zero, zero with leading zeros, or `0` with
  valid extension) followed by `CRLF`; the trailer section is zero or more field lines
  ending with a final empty `CRLF`. An empty chunked body is exactly `0\r\n\r\n`.
- `Content-Encoding` (for example gzip) is independent of transfer coding: chunked applies
  to the transfer of encoded octets. An unsupported content-coding is an explicit
  content/protocol error, not a reason to return still-compressed bytes as plain body.

#### 2.4.3 Chunk parsing state machine and limits

- Parse incrementally from `SIZE_LINE -> CHUNK_DATA -> DATA_CRLF -> ... -> LAST_CHUNK ->
  TRAILERS -> DONE`; every state must work when input arrives one byte at a time and must
  not require the whole body in memory before dispatch.
- Never preallocate `chunk-size` or total length before validating limits. Enforce
  per-chunk limit, cumulative decoded body limit (current default `HTTP_MAX_BODY_SIZE` or
  a route-specific override), chunk-size line/extension limit, and trailer line count/blob
  limit. Violations fail with 413 (body too large), 431 (header/trailer too large) or 400
  as appropriate before reading further bytes; after sending an error the connection
  must close rather than attempt to resynchronize leftover chunks.
- Slow or incomplete chunk lines/data are bounded by the request/read deadline or idle
  timer (slowloris protection). A timeout returns the framework timeout error and closes
  the stream/connection.
- Streaming handlers receive chunks with backpressure; if the consumer cannot keep up,
  stop reading from the transport instead of growing an unbounded queue. The parser must
  not hold more than the configured chunk/in-flight budget.
- If a malformed chunk is found before any response bytes were sent, the server may send
  400 (413/431 for limits) with `Connection: close`; if response headers were already
  sent, it must abort/close the connection. A client receiving malformed/truncated chunked
  framing returns a protocol/partial-response error and closes/rejects that connection.

#### 2.4.4 Trailers

- Trailers are parsed only after the last chunk and before the final `CRLF`; they use the
  same field grammar as headers (token name, OWS, no obs-fold, CRLF).
- Trailer field count, line length, total size and name/value validation share the
  configured header limits. A trailer section larger than the limit is 431/400.
- Forbidden trailer fields include message-framing, routing, connection-control and
  security-sensitive headers such as `Content-Length`, `Transfer-Encoding`, `Host`,
  `Connection`, `Trailer`, `TE`, `Upgrade`, `Keep-Alive`, `Proxy-Connection`,
  `Authorization`, `Proxy-Authorization`, `Cookie`, `Set-Cookie`, and payload-processing
  fields such as `Content-Encoding`/`Content-Type`/`Content-Range`. Receiving a forbidden
  trailer field is a 400 protocol error; it must not be merged into trusted headers.
- Trailers are exposed to the adapter as a separate trailing collection (the normalized
  session model), not merged over initial headers. If a handler exposes a merged view, a
  trailer must never overwrite a header with the same name. A `Trailer` header in the
  initial headers is advisory only and does not authorize forbidden fields.
- For HEAD/1xx/204/304 and chunked responses with no body, trailer rules follow the same
  framing rules; gRPC trailers are defined separately in section 3.5.

#### 2.4.5 Framing error mapping

| Condition | Server response / error | Client result |
| --- | --- | --- |
| Malformed request line/headers/chunk syntax | 400 `HTTP_MALFORMED_REQUEST`, close | `HTTP_MALFORMED_RESPONSE` |
| Header line/count/block too large | 431 `HTTP_HEADER_TOO_LARGE` | `HTTP_HEADER_TOO_LARGE` |
| Duplicate conflicting `Content-Length`, `TE` + `CL` | 400, close | `HTTP_MALFORMED_RESPONSE` |
| Unsupported/duplicate/non-final `Transfer-Encoding` | 400 (or explicit 501 policy), close | `HTTP_PROTOCOL_UNSUPPORTED`/`HTTP_MALFORMED_RESPONSE` |
| Chunk size overflow or invalid hex | 400, close | `HTTP_MALFORMED_RESPONSE` |
| Body/chunk/trailer exceeds limit | 413 / 431, close | `HTTP_BODY_TOO_LARGE`/`LIMIT_EXCEEDED` |
| EOF/timeout before terminating chunk | close (400 only if no response started) | `HTTP_PARTIAL_RESPONSE`/`CONNECTION_TIMEOUT` |
| Forbidden trailer field | 400, close | `HTTP_MALFORMED_RESPONSE` |
| Response has neither `Content-Length` nor `Transfer-Encoding`, and is not bodyless | n/a (the server always frames) | Body read to the peer's close; the connection is not reused afterwards |

### 2.5 Interim responses and 100-continue

- A server that supports `Expect: 100-continue` must inspect routing/auth/size limits from
  the request headers first. If it will accept the body it sends `HTTP/1.1 100 Continue`
  followed by `CRLF CRLF` before reading body bytes; if it rejects the request it may send
  the final 4xx/5xx immediately without reading an unsent body, and must close if the
  client may still send one. A client must not send the body until 100 or a configured
  continue-wait timeout expires (then send or cancel per policy), and must handle a final
  error received instead of 100.
- A client treats 100 and other 1xx responses as interim: it skips them until a final
  response (except 101, which changes the protocol). A server must not treat a 1xx as a
  final response or count it toward keep-alive request limits.
- 1xx responses carry no body and must not carry chunked framing; malformed interim
  responses are protocol errors. `103 Early Hints` may be ignored as interim if not
  supported; an unknown 1xx status is still interim until the final response.
- `Expect` with an unknown expectation value returns 417; malformed Expect values are
  400. If the server does not support 100-continue it must follow HTTP/1.1 fallback rules
  (send the final response, close if an unread body remains) and must not hang waiting
  for a body the client is waiting to send.

### 2.6 Upgrade and 101 Switching Protocols

- A client upgrade request carries `Connection: Upgrade` and `Upgrade: <token>` (and
  `HTTP2-Settings` for an enabled h2c upgrade). A server may upgrade only when it has a
  configured handler for the requested protocol and policy allows it; otherwise it
  ignores the upgrade and serves a normal HTTP response (or returns an explicit error
  when policy requires it), never a bare 101.
- On success the server sends `101 Switching Protocols` with matching `Upgrade` and
  `Connection: Upgrade`; 101 has no body, no chunked framing and no trailers. Immediately
  after the 101 the connection is handed to the new protocol parser with any bytes already
  read preserved in order; the HTTP parser must not consume those bytes.
- Requests with an upgrade must not carry an unread chunked/large body unless the upgrade
  protocol explicitly defines how it is consumed; otherwise reject/close. Upgrade is
  distinct from `CONNECT`: a 2xx CONNECT response establishes a tunnel without 101.
- By default an HTTP client that receives 101 without an enabled upgrade handler rejects
  it with `HTTP_PROTOCOL_UNSUPPORTED` (as the current client does) and closes the
  connection. HTTP/2 has its own upgrade rules: TLS ALPN `h2` and plaintext h2c prior
  knowledge are preferred; `Upgrade: h2c` is opt-in and must preserve stream 1 semantics,
  or negotiate normally as HTTP/1.1 if not enabled.

### 2.7 Connection reuse and pipelining

- HTTP/1.1 defaults to persistent connections unless `Connection: close` is present;
  HTTP/1.0 requires `Connection: keep-alive` to reuse. A peer may send `Connection:
  close` to end reuse after the current response.
- `Connection` tokens are case-insensitive and may list multiple hop-by-hop names;
  `close` anywhere disables reuse. A response whose framing is neither length-delimited
  (chunked or valid Content-Length) nor on a bodyless status/response must close the
  connection instead of reading until EOF for keep-alive.
- Sequential requests on a reused connection are parsed in order; pipelined requests have
  their responses emitted in request order. Two bounds apply, both configurable through
  `HttpLimits`: `max_pending_input_size` caps the bytes one connection may hold while a
  request is still incomplete, and `max_pipelined_requests` caps how far the server runs
  ahead of a peer that pipelines without reading. A peer past the input cap is answered
  **431** when its header block never ended, and **503** when the headers are complete and
  it is simply pipelining faster than it reads; either way the connection closes. The
  depth counts one burst rather than one connection -- it starts over whenever the receive
  buffer drains -- so a long-lived client that pipelines in rounds is not retired for
  having been busy once. Idle and max-requests-per-connection timeouts apply
  (`HTTP_KEEP_ALIVE_TIMEOUT_SECONDS`, `HTTP_KEEP_ALIVE_MAX_REQUESTS_PER_CONNECTION` are
  current defaults). A malformed request closes the connection after its error response.
- Keep-alive reuse is never allowed across a protocol upgrade/error or after an
  incomplete message; a client discards stale bytes before reusing a connection.

### 2.8 Redirects (client policy)

Redirect responses are handled by the HTTP client adapter, not by a transparent server
rewrite; a server must not automatically turn non-redirect statuses into redirects.

| Status | Meaning | Followed method/body rule |
| --- | --- | --- |
| 301 Moved Permanently | Permanent redirect | `POST` becomes `GET` (the browser/curl convention); every other method keeps its token and body |
| 302 Found | Temporary redirect | Same rule as 301: `POST` becomes `GET`, other methods keep their token and body; use 307/308 when the POST must stay a POST |
| 303 See Other | Redirect to retrieval | Always switch to `GET` except `HEAD` remains `HEAD`; drop request body |
| 307 Temporary Redirect | Temporary redirect preserving method | Preserve method and body; requires replayable body |
| 308 Permanent Redirect | Permanent redirect preserving method | Preserve method and body; requires replayable body |

- Resolve relative `Location` using RFC 3986 reference resolution; reject missing/empty
  or invalid Location (protocol error). `Location` is parsed and forwarded through the
  same target validation as a normal request.
- A redirect to the same URL or a cycle stops after a configurable maximum hop count
  (default small, bounded); exceeding the cap returns a redirect-limit error, never an
  infinite loop.
- This client is bound to one `host:port`: a `Location` naming another authority, or an
  `https://` target, is answered with `HTTP_REDIRECT_CROSS_ORIGIN` rather than dialled.
  That removes the credential question instead of solving it, and is the deliberate
  contract until cross-authority following exists. An implementation that does follow
  must strip `Authorization`, `Proxy-Authorization`, `Cookie` and other credential
  headers unless the target is explicitly authorized to receive them, and `Set-Cookie`
  follows the client's cookie policy rather than an adapter implication.
- A non-replayable/streaming request body cannot follow a 307/308; return an explicit
  error rather than sending a truncated/empty body. 303/301/302 rewrites that discard the
  body may follow without replaying it. Redirects are not followed for `CONNECT`, an
  active `Upgrade` handshake, or after response body streaming has been committed to the
  caller.

### 2.9 Server response rules

- The server emits `Content-Length` when the body length is known and chunked when it
  streams an unknown-length body over HTTP/1.1; HTTP/1.0 responses cannot use chunked and
  must close without a length if streaming, unless the handler buffers under the body
  limit. A response to `HEAD`/1xx/204/304 has no body and no chunked framing.
- A response status line carries the protocol version policy, numeric status and bounded
  reason phrase; internal error text is not copied into reason phrases or headers.
  `Allow` is included on 405 and `OPTIONS` responses; `Content-Type`/`Content-Length`
  rules follow the representation returned by the handler.
- After response headers/status are committed, errors cannot rewrite the status; the
  server aborts the stream/connection (or sends terminating trailers where the protocol
  supports them) and increments the error metric.

## 3. HTTP/2 profile

### 3.1 h2 and h2c negotiation

- TLS uses ALPN: `h2` selects HTTP/2, `http/1.1` selects HTTP/1.x. Plain TCP may use h2c
  prior knowledge (the `PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n` connection preface) or an
  opt-in HTTP/1.1 `Upgrade: h2c` carrying `HTTP2-Settings`; without either, a plaintext
  listener is HTTP/1.x. `ProtocolMux` performs ALPN/preface selection and hands already
  read bytes to the selected parser.
- A mismatched preface/ALPN result fails explicitly (close with a protocol error) and does
  not attempt HTTP/1 parsing of an HTTP/2 frame stream or vice versa. The ALPN half is
  decided by each endpoint before it writes a frame of its own: `http2::Client` finishes the
  handshake, then refuses a negotiated protocol other than `h2` with `TLS_ALPN_MISMATCH`
  instead of sending the preface, and `Http2Server` refuses the same before it creates a
  connection -- in `adopt` for a transport another listener handed over, and in its own
  accept loop once the record layer's handshake settles -- so not even our SETTINGS goes out
  to a peer that would never parse it. Empty ALPN is answered by where the handshake
  happened: on a plaintext listener it is h2c prior knowledge and stays admitted, while an
  `https` handshake that settled on nothing is a peer that declined (`h2` is the ALPN of
  `https` per RFC 9113 section 3.2) and is refused. Each refusal is counted once as
  `tinyrpc_tls_alpn_rejections_total{side,protocol}` and logged with the protocol it saw.

### 3.2 Pseudo-headers, methods and headers

- HTTP/2 request pseudo-headers `:method`, `:scheme`, `:path`, `:authority` must appear
  before regular fields, exactly once where required, and obey the method token rules in
  2.2 (case-sensitive; invalid token -> connection/stream protocol error). `CONNECT` uses
  `:authority` and omits `:scheme`/`:path` in standard form; extended CONNECT is reserved
  behind its SETTINGS capability and must not be accepted unless configured.
- `:path` must be non-empty and valid for the method (`*` only for `OPTIONS`); `:method`
  unknown tokens are valid extension methods but must follow route/405/501 rules above.
  `:scheme` must be `http` or `https` consistent with TLS.
- Connection-specific headers (`connection`, `keep-alive`, `proxy-connection`,
  `transfer-encoding`, `upgrade`) are prohibited in HTTP/2; `te` is allowed only with
  value `trailers` (case-insensitive) where gRPC/trailers are used. Header names must be
  lowercase on the wire; uppercase names, NUL/CR/LF/control characters, duplicate
  pseudo-headers, pseudo-headers after regular fields, and `content-length`/`:path`
  inconsistencies are protocol errors.
- Header list size/count, HPACK table size and CONTINUATION fragment limits are enforced
  (`HTTP2_MAX_HEADER_LIST_SIZE`, `HTTP2_MAX_HEADER_COUNT`, `HTTP2_HEADER_TABLE_SIZE`,
  `HTTP2_MAX_CONTINUATION_COUNT` are current defaults); an oversized/malformed header
  block resets the stream or closes the connection with the HTTP/2 error code, never
  truncates silently.
- Chunked transfer coding does not exist in HTTP/2; DATA frames delimit the body and
  `Content-Length`, when present, must equal the total DATA payload or be a stream
  protocol error. Trailers are a trailing HEADERS block with END_STREAM.

### 3.3 Streams, flow control and shutdown

- Stream states follow RFC 9113 (idle/open/half-closed/closed); DATA after END_STREAM,
  HEADERS on a closed/even client-invalid stream, WINDOW_UPDATE on a closed stream or
  invalid frame sizes are connection/stream errors (RST_STREAM vs GOAWAY) not ignored.
- Flow control is enforced in both directions: send windows are respected, received DATA
  returns window credit according to consumption/backpressure, and a peer exceeding
  `HTTP2_MAX_FRAME_SIZE` or stream/message budgets is reset with `ENHANCE_YOUR_CALM`/
  `FLOW_CONTROL_ERROR`/`FRAME_SIZE_ERROR` as appropriate. A slow consumer must stop
  consuming and let the window close rather than buffer unbounded.
- SETTINGS are validated and bounded (`HTTP2_MAX_SETTINGS_COUNT`), unknown settings are
  ignored as RFC requires, and changes take effect as specified. Concurrent streams are
  bounded by `HTTP2_MAX_CONCURRENT_STREAMS` and the server's in-flight limits.
- The frames that cost more to answer than to send are budgeted per RFC 9113 section
  10.5: PING, SETTINGS, zero length frames, CONTINUATION and PRIORITY are counted per
  connection and per window (`HTTP2_FRAME_BUDGET_WINDOW_MS`, limits
  `HTTP2_MAX_PINGS_PER_WINDOW`, `HTTP2_MAX_SETTINGS_PER_WINDOW`,
  `HTTP2_MAX_EMPTY_FRAMES_PER_WINDOW`, `HTTP2_MAX_CONTINUATIONS_PER_WINDOW` and
  `HTTP2_MAX_PRIORITY_PER_WINDOW`), and a spent budget closes the connection with
  `ENHANCE_YOUR_CALM`. Acknowledgements are exempt.
- Graceful shutdown sends GOAWAY with the last accepted stream id, stops accepting new
  streams, lets accepted streams finish within a bounded grace period, then closes.
  Cancellation is RST_STREAM with the appropriate error code; handlers/sessions observe
  cancellation and release resources.
- Informational responses use HEADERS without END_STREAM (no DATA body); `101` does not
  exist in HTTP/2 (use extended CONNECT or ALPN/preface). Server push is not part of this
  contract and is rejected/disabled unless explicitly advertised.

### 3.4 Trailers

- Trailers are a trailing HEADERS block with END_STREAM, containing regular fields only
  (no pseudo-headers), validated against the same header count/list limits and forbidden
  fields as HTTP/1.x trailers (section 2.4.4). They are delivered separately in the
  normalized stream model and must not be merged over initial headers.
- A trailers block after the peer already sent END_STREAM, or a DATA frame after trailers,
  is a stream protocol error.

### 3.5 gRPC over HTTP/2

- gRPC requests use HTTP/2, `:method POST`, `:path /package.Service/Method`,
  `:scheme`/`:authority`, `content-type: application/grpc` (or an explicitly supported
  gRPC content subtype), and `te: trailers` metadata. HTTP/1.1 gRPC is not supported.
- Each gRPC message body is an HTTP/2 DATA payload containing one or more 5-byte framed
  messages: 1-byte compressed flag + 4-byte big-endian message length + message bytes,
  bounded by `GRPC_MESSAGE_LIMIT`. The flag is 0 or 1 and nothing else: 1 requires a
  negotiated gRPC compression encoding, and 2 through 255 is a malformed message
  (`GRPC_INVALID_MESSAGE` / `INVALID_ARGUMENT`), not a third state and not a marker for
  "somehow compressed". An unknown/unnegotiated encoding is an explicit error, not
  plaintext.
- Unary responses carry initial HEADERS (`:status 200`, `content-type`), DATA message(s),
  and trailing HEADERS containing `grpc-status` (numeric) and optional `grpc-message`.
  A call that produces no message uses Trailers-Only HEADERS with `:status 200` (or the
  HTTP error status where gRPC mapping requires) plus gRPC status/trailers, without a
  DATA body. Malformed message prefix/length or missing `grpc-status` is a gRPC protocol
  error (`INTERNAL`/`INVALID_ARGUMENT`), not success.
- Status mapping uses `grpc_status_from_error` in `include/tinyrpc/http2/grpc.hpp` and
  preserves the gRPC numeric vocabulary; `grpc-message` is percent-encoded as the gRPC
  wire format asks and bounded to 128 bytes of encoded text. `grpc-timeout` (units `H`,
  `M`, `S`, `m`, `u`, `n`) sets the call deadline;
  timeout -> `DEADLINE_EXCEEDED`, stream reset/cancel -> `CANCELLED`, auth failures ->
  `UNAUTHENTICATED`/`PERMISSION_DENIED`, resource limits -> `RESOURCE_EXHAUSTED`.
- Metadata maps to HTTP/2 regular headers (lowercase names); `authorization: Bearer`
  follows the common auth path (`GrpcBridge` currently maps it to the native auth token),
  and arbitrary peer headers do not become trusted identity fields. Binary metadata keys
  (`-bin`) use their documented base64 wire encoding only when supported; unsupported
  metadata must not be misinterpreted.
- The current implementation covers unary gRPC over h2c/HTTP/2 with `GrpcRequest`/
  `GrpcReply` and Trailers-Only; streaming RPCs and generic non-gRPC HTTP/2 method
  handling are planned extensions (section 6). Interoperability tests target standard
  gRPC peers (grpc-go, `grpcurl`) and HTTP/2 frame/HPACK conformance tests.

## 4. HTTP/session adapter contract

### 4.1 Normalized mapping

An HTTP adapter maps its wire messages into the session model in
[`wire_protocol.md`](wire_protocol.md#3-protocol-neutral-session-model):

- HTTP request method -> normalized `method`; request-target/path -> `target`; HTTP
  version -> protocol profile; headers -> ordered metadata with protocol control fields
  kept distinct; body/chunks -> body or stream; trailers -> trailing metadata;
  `Host`/`:authority` + peer address -> routing/authority information (not authenticated
  identity); deadline/cancel -> call deadline/cancel token.
- HTTP status/headers/body/trailers -> normalized response status (mapped to
  `ErrorCode`/gRPC status), metadata, body/stream and trailing metadata. Status is
  committed at first response HEADERS/status line.
- HTTP-specific semantics (method safety/idempotency, redirect handling, 100-continue,
  upgrade) are resolved by the adapter/route policy before calling the common service
  pipeline; they are not reimplemented inside handlers or interceptors.

### 4.2 Protocol selection

A listener selects HTTP/1.x, HTTP/2, gRPC (HTTP/2 profile) or reserved profiles through
explicit configuration, `ProtocolMux`/ALPN, HTTP Upgrade, or a dedicated port. Selection
is once per connection; after selection all bytes (including bytes read during decision)
go to that parser. A peer requesting an unknown protocol/profile gets an explicit failure
or connection close; no heuristic fallback across parsers.

### 4.3 Pipeline reuse, limits and backpressure

- Every normalized request invokes the existing service registry, authorization,
  interceptor chain, identity/peer/rate limiters, metrics, tracing and audit paths.
  Authentication uses the common credential/token path, never a protocol-specific bypass.
- Request header/body/stream/trailer limits are applied at parse time and as normalized
  request limits; handler queues and streaming buffers are bounded. Backpressure follows
  transport/session flow control; a slow consumer cannot make the adapter buffer an
  unbounded body/stream.
- Blocking work (DNS, discovery, blocking exporters) stays off the reactor thread;
  handlers/stream callbacks obey the same no-block rule as native RPC handlers.

### 4.4 Status and error mapping

| Framework condition | HTTP/1.x status | HTTP/2 / gRPC status | Notes |
| --- | --- | --- | --- |
| Invalid/malformed peer message | 400 | HTTP/2 protocol error / `INVALID_ARGUMENT` | Close connection or reset stream per layer |
| Resource/body/header limit | 413 / 429 / 431 / 503 | `RESOURCE_EXHAUSTED` / `ENHANCE_YOUR_CALM` | 413 for a declared body over the cap, 429 for a rate limit, 431 for a header block that never ended, 503 for a pipelined burst past the depth limit |
| Not found / unknown path | 404 | `NOT_FOUND` / `UNIMPLEMENTED` (gRPC path) | gRPC unknown service/method -> `UNIMPLEMENTED` |
| Method not allowed | 405 + `Allow` | HTTP 405 / `UNIMPLEMENTED` | gRPC rejects non-POST |
| Auth/permission | 401/403 | `UNAUTHENTICATED`/`PERMISSION_DENIED` | Same auth pipeline as native |
| Timeout | 408/504 (where a response can be sent) | `DEADLINE_EXCEEDED` | Call deadline applies end-to-end |
| Cancel/reset | close/abort | `CANCELLED` | Idempotent cleanup |
| Internal failure | 500 | `INTERNAL` | Bounded message; no internal secrets; a handler that throws is caught at the dispatch boundary and answered here |

Native `ErrorCode`/`RpcStatus` mappings remain authoritative; HTTP/gRPC status mappings
are derived, and unknown received status codes are preserved or mapped to an explicit
unknown/error code without being treated as success.

### 4.5 Shutdown and cancellation

- Graceful shutdown stops accepting new connections/streams, sends protocol shutdown
  signals (HTTP/1.x `Connection: close` after current response; HTTP/2 GOAWAY; gRPC
  status `UNAVAILABLE`/`CANCELLED` for unstarted calls where required), and drains
  accepted work within a bounded grace period before closing.
- Connection close is idempotent, releases buffers/timers/streams without throwing, and
  cancels in-flight calls so handlers observe cancellation. Timeouts use the configured
  call/read/idle limits and never reset per-read for a single request deadline.

## 5. Thrift over HTTP/THeader (reserved)

Thrift is a reserved adapter profile, not implemented in this release. If a Thrift HTTP
carriage is added, it uses the HTTP adapter above and the normalized session model:

- The profile must declare supported wire protocol(s) (binary/compact), transport framing
  (framed where applicable), and HTTP method(s). The default is `POST` to the configured
  Thrift handler path; other methods are rejected with 405/501 per section 2.2 unless a
  documented profile requires them.
- Thrift binary/compact messages map to request body bytes without re-encoding; sequence
  ids, message types (call/reply/exception/oneway) and Thrift exceptions map to the
  normalized request/response/status contract. `Content-Type` and optional THeader
  metadata are validated according to the declared profile; unsupported media/profile is
  415/400/501, never parsed as another profile.
- Thrift over HTTP obeys HTTP framing (Content-Length/chunked rules in 2.4 on HTTP/1.x,
  DATA frames on HTTP/2) and the same limits, timeouts, cancellation, backpressure, auth,
  interceptor, metrics/tracing/audit and graceful-shutdown rules as other adapters.
- Plain Thrift TCP (framed/unframed + binary/compact over TLS where configured) is covered
  by the reserved adapter in [`wire_protocol.md`](wire_protocol.md#7-thrift-mapping-requirements-reserved);
  no C++ ABI or internal-header dependency is part of the interop contract.

## 6. Current implementation snapshot and gap matrix

This section records what is actually implemented in the tree at the time of this
document; it is not a compatibility promise for future behavior.

### 6.1 Shipped baseline

- **HTTP/1.x message parser and server** (`http/http_message.hpp`, `http/http_server.hpp`):
  `HttpMethod` is a token struct, so the nine standard methods and any valid extension
  token share one representation and the parser keeps the spelling it read (`get` stays
  `get`). Request targets are classified into origin, absolute, authority and asterisk
  form by a helper the server and the client both use. Header names must be tokens and
  header values field-values, so CR/LF injection, an empty name and whitespace before
  the colon are rejected; the `HTTP_MAX_*` defaults moved into a configurable
  `HttpLimits` carried by the server and client options, and the server's own bounds are
  `max_pending_input_size` (what one connection may buffer while a request is incomplete)
  and `max_pipelined_requests` (the burst depth it answers before refusing one more).
  A status is an `HttpStatus{code, phrase}` taken from the single `codes` table rather
  than a bare integer, so an answer names its own reason phrase and a server that answers
  503 cannot drift from the phrase it documents. `HttpResponse::serialize` writes the
  version it is given, suppresses the body and the `Content-Type` of a bodyless status
  (1xx, 204, 205, 304) and of a `HEAD` request -- a 205 still advertises
  `Content-Length: 0` -- drops a header value that would inject a line, and
  `HttpResponse::redirect` builds a 3xx with a validated `Location`. The server routes on
  the method token: an exact hit wins, `HEAD` falls back to the `GET` route with the body
  suppressed, `OPTIONS` on a known path and every 405 carry a deduplicated `Allow`
  (`HEAD` added when `GET` is served, `OPTIONS` always), `OPTIONS *` answers every method
  the table serves, and an unknown path stays 404. Handler exceptions are caught at the
  dispatch boundary -- one 500, keep-alive dropped, the reactor and its other connections
  untouched -- and a connection ends through a single path that cancels its timer,
  unregisters its descriptor and retires it from the live set, so `connection_count()`
  drops the moment a peer sees EOF. Request chunked decoding, a chunked response encoder,
  100-continue and Upgrade remain unimplemented.
- **HTTP/1.x client** (`http/http_client.hpp`): the method surface is
  `get/head/post/put/patch/del/options` plus `request(method_token, ...)`, so an
  extension method and `OPTIONS *` are expressible. The builder writes `Host`,
  `Content-Length` and `Content-Type` once each, uses an absolute-form target's own
  authority, and refuses a caller `Content-Length` that disagrees with the body or a
  caller `Transfer-Encoding`. Responses decode `Content-Length` and chunked bodies,
  enforce response size limits and drop trailers after decoding. A `HEAD` answer is
  bodyless, interim `1xx` and `101` answers are refused with
  `HTTP_PROTOCOL_UNSUPPORTED`, an unknown transfer coding is refused explicitly, and a
  response with no framing is refused with `HTTP_MALFORMED_RESPONSE` instead of being
  read as empty. Redirects are followed (301/302 POST->GET, 303 to GET, 307/308
  replayed) up to `HTTP_MAX_REDIRECTS`, with cross-authority targets refused. Response
  framing supports reuse when it is length-delimited and the peer did not ask to close.
- **HTTP/2 and gRPC baseline** (`http2/server.hpp`, `http2/client.hpp`, `http2/grpc.hpp`,
  `rpc/grpc_bridge.hpp`): implements HTTP/2 framing, HPACK, SETTINGS, flow control,
  GOAWAY/RST_STREAM, h2c preface, and a gRPC unary endpoint/bridge over HTTP/2;
  `GrpcBridge` maps `/package.Service/Method`, auth bearer metadata and errors to gRPC
  status and rejects async/streaming service methods as `UNIMPLEMENTED`. Both ends enforce
  their receive windows with checked arithmetic and validate frame flags, padding and
  priority per RFC 9113; the server budgets the frames that cost more to answer than to
  send (section 10.5), catches handler exceptions at the dispatch boundary, requires a
  unary body to be exactly one message and validates reply metadata; the client
  reassembles a response header block split across CONTINUATION frames, strips DATA padding
  and decodes `grpc-message`. The HTTP/2 server's contract is gRPC-oriented
  (`GrpcRequest`/`GrpcReply`); it is not yet a generic
  HTTP/2 application server with arbitrary method/body routes. `ProtocolMux` provides
  ALPN/preface selection between HTTP/1.x and HTTP/2 on one listener; HTTP/1.1 `Upgrade:
  h2c` is not implemented.
- **Thrift**: not implemented; only the reserved contracts in this document and
  `wire_protocol.md` apply.

### 6.2 Gap matrix

| Capability | Current state | Target contract |
| --- | --- | --- |
| HTTP method token vocabulary | Token struct: nine standard methods plus any valid extension token, spelling preserved; the server routes on the exact token | Done (parser and client #112, server #113) |
| HTTP/1.x request chunked decoding | Decoded incrementally through `BodyReader` with extension, trailer and size limits | Done |
| HTTP/1.x response chunked encoding | `route_stream()` answers with chunked framing, early head flush and trailers; the whole-response path still uses `Content-Length` | Done |
| Chunk extensions / trailers | Extensions tolerated; the trailer section is validated and exposed on `HttpResponseMessage::trailers` | Done |
| HTTP/1.x `100-continue` and other 1xx | Server answers `100` before reading the body and `417` for an unknown expectation; the client skips interim answers up to `HTTP_MAX_INTERIM_RESPONSES` | Done |
| HTTP/1.x `Upgrade`/`101` | `Options::upgrade` receives the transport and the bytes read past the head, and `ProtocolMux` wires `h2c` to its HTTP/2 arm. The client still refuses `101` | Server side done; the client handshake stays with the streaming client |
| Redirects | Followed: 301/302 POST->GET, 303->GET, 307/308 replayed, `HTTP_MAX_REDIRECTS` cap, cross-authority refused | Credential/downgrade policy once cross-authority following exists (2.8) |
| HEAD/OPTIONS/TRACE/CONNECT | Client surface complete; the server answers `HEAD` from the `GET` route, sends `Allow` on 405 and `OPTIONS`, answers `OPTIONS *` from the whole table, and leaves `TRACE`/`CONNECT` unregistered | Disabled-by-default policy for `TRACE`/`CONNECT` (2.2) |
| HTTP/1.x server input bounds | `max_pending_input_size` and `max_pipelined_requests` enforced, mapped to 431/503 (413 for a declared body, 400 for a malformed message); a chunked body is decoded as it arrives, so the pending input never holds a whole upload | Done |
| Handler failure on the server | Caught at the dispatch boundary: one 500, that connection closed, in-flight count balanced | -- |
| Connection teardown | One path cancels the timer, unregisters the descriptor and retires the connection from the live set | -- |
| Generic HTTP/2 application semantics | gRPC unary endpoint only | Full method/header/DATA/trailers/streams contract (3) |
| HTTP/2 streaming/upgrade h2c | HTTP/2 framing/flow control present; `Upgrade: h2c` on an HTTP/1 connection hands it to the HTTP/2 arm with the buffered bytes | Done |
| gRPC streaming / HTTP/1 gRPC | Streaming rejected (`UNIMPLEMENTED`); HTTP/2 only | Streaming profile over HTTP/2, no HTTP/1 gRPC (3.5) |
| Thrift adapter (TCP/HTTP/THeader) | Not implemented | Reserved profile contract (5 and wire_protocol.md §7) |
| HTTP/session unified adapter + limits | Separate HTTP/1 and gRPC paths | Normalized model and common pipeline reuse (4) |

### 6.3 Conformance fixture coverage

Shared fixtures live in `tests/conformance/fixtures/` with the format and operations
specified in `README.md` there. They cover the implemented baseline only:

- `http1_baseline.txt`: the current HTTP/1 parser contract — method tokens carried
  verbatim (an extension `PROPFIND` and a lower-case `get` included), `Content-Length`
  bodies, HTTP/1.0 and HTTP/1.1 keep-alive rules, header trimming, pipelined trailing
  bytes, truncated requests, malformed request lines/headers, unsupported methods,
  `Transfer-Encoding` and duplicate/non-numeric `Content-Length` rejection, and
  header-count/header-size/body-size limits;
- `grpc_framing.txt`: five-byte message prefix encode/decode/peek, compressed-flag,
  truncation and limit errors, status names/mappings and trailer serialization;
- `native_v1.txt`: frame header and frame round-trips, PING legacy/extended negotiation,
  window credit and negative frame shapes.

Vectors for the gap-matrix items above (full method vocabulary, chunked framing/trailers,
redirects, interim responses, Upgrade, HTTP/2 stream behaviors, gRPC streaming and Thrift
profiles) are added with the issue that implements each capability; fixtures are not
written ahead of the implementation. Thrift reserved cases, when added, must assert an
explicit unsupported-profile failure rather than inventing wire fixtures.

## 7. Compatibility and versioning

HTTP/1.x, HTTP/2 and gRPC wire behavior changes follow
[`release_policy.md`](release_policy.md) and the adapter contract in
[`wire_protocol.md`](wire_protocol.md#8-versioning-compatibility-and-fixture-contract).
Additive features (for example a new optional method/status or header) must not change
existing message interpretation silently; peers that do not negotiate a profile or
capability receive an explicit error or documented HTTP/gRPC status. Public C++ types and
headers are covered separately by [`public_api.md`](public_api.md); no C++ internal
layout is part of this protocol contract.
