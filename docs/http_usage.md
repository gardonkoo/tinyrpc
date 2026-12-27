# HTTP usage

Using the HTTP data plane: the admin server and its metrics, the HTTP/1.x
client, and the HTTP/2 and gRPC interop layer. Protocol semantics and the
conformance gap matrix stay in [http_protocol.md](http_protocol.md) and the
route contract in [http_admin_api.md](http_admin_api.md).

## HTTP admin server and metrics

`include/tinyrpc/metrics/registry.hpp` is a process wide registry with
counters, gauges and histograms. `render()` produces Prometheus text exposition
(`# HELP`, `# TYPE`), names and label names are validated and truncated to the
documented limits, and access is serialized by a mutex so scrape and update can
run on different threads.

Every metric can carry labels, and histograms emit cumulative `_bucket`, `_sum`
and `_count` series:

```cpp
registry.add_counter("tinyrpc_rpc_method_requests_total", "requests by method",
                     {{"service", "EchoSvc"}, {"method", "Echo"}});
registry.observe_histogram("tinyrpc_rpc_handler_seconds", "handler latency",
                           {{"service", "EchoSvc"}, {"method", "Echo"}}, 0.0032);
```

Label values are escaped in the exposition text, label sets are sorted so the
same logical series always maps to one entry, and the default histogram bounds
(`kDefaultHistogramBounds`) span one microsecond to five seconds.

`RpcServer` exports these families once `set_metrics()` is called, and every one
of them that can be sliced by listener carries the bound address as an `endpoint`
label:

| Family | Labels | Meaning |
| --- | --- | --- |
| `tinyrpc_rpc_requests_total` | `endpoint` | requests received |
| `tinyrpc_rpc_failures_total` | `endpoint` | requests that produced an error |
| `tinyrpc_rpc_status_total` | `endpoint`, `status` | responses by outcome |
| `tinyrpc_rpc_endpoint_handler_seconds` | `endpoint` | handler latency histogram per listener |
| `tinyrpc_rpc_queue_seconds` | `endpoint` | async wait for a worker thread |
| `tinyrpc_rpc_method_requests_total` | `service`, `method` | requests by method |
| `tinyrpc_rpc_handler_seconds` | `service`, `method` | handler latency histogram by method |

The per method families deliberately omit `endpoint`: multiplying them by the
number of listeners would put `endpoints * methods` series in the registry, which
is why the latency slice per listener is its own histogram instead. The endpoint
label is `host:port` of the listener the reactor serves, assigned when `start()`
binds it; a restart on a different port re-resolves the series rather than
recording into the old address.

`tinyrpc_rpc_queue_seconds` covers the async handler path only: it times the gap
between a frame being handed to the worker pool and a worker picking it up, while
`tinyrpc_rpc_endpoint_handler_seconds` for that path starts when the worker
picked it up and ends when the reply is written. A pool that is too small shows
up as a growing queue histogram, not as slow handlers; synchronous handlers have
no queueing and are not sampled in it.

The string based helpers are for call sites that touch a metric once. A path
that records on every request resolves the series first and keeps the handle,
because updating one is lock free and allocates nothing:

```cpp
// Resolved once per service method, then used on every call.
tinyrpc::metrics::Registry::Series* series =
    registry.series("tinyrpc_rpc_method_requests_total", "requests by method",
                    tinyrpc::metrics::Registry::Type::Counter,
                    {{"service", "EchoSvc"}, {"method", "Echo"}})
        .value();
series->add();
```

`RpcServer` does exactly that: one handle table per reactor, resolved on the
first request a method sees, so the request path only performs atomic updates.
Series are counted against `METRICS_MAX_METRIC_COUNT` (4096, sized for the worst
case of a fully labeled server plus room for application metrics), and `size()`
reports series rather than families.

`include/tinyrpc/http/http_server.hpp` is a deliberately small HTTP/1.x server
on top of the same reactor: incremental reads, bounded request line (1 KiB),
headers (8 KiB / 64 fields) and body (64 KiB), optional keep-alive reuse per
the negotiation rules below, and `TRUNCATED` returned to the caller when more
bytes are needed. `include/tinyrpc/http/admin_server.hpp` adds the fixed
routes:

```cpp
tinyrpc::metrics::Registry registry;
tinyrpc::http::AdminServer admin(reactor, registry);
admin.set_metrics_refresher([&server](tinyrpc::metrics::Registry& target) {
    server.publish_metrics(target);  // gauges from live state
});
server.set_metrics(&registry);                 // request / failure counters
admin.set_change_callback([](std::uint64_t version, const auto& snapshot) {
    // re-apply governed limits after a config change
});
admin.start("127.0.0.1", 9100);
```

| Route | Behaviour |
| --- | --- |
| `GET /health` | `200 ok`, plain text; liveness, answers while draining |
| `GET /ready` | `200 ready`, or `503 draining` once the plane drains or the readiness callback returns false |
| `GET /metrics` | Prometheus text, refresher runs before rendering |
| `GET /admin/config` | `{
    "version" : n, "config" : {
        ...
    }}` |
| `POST /admin/config` | validates the whole JSON object, then applies it, bumps the version and calls the change callback |
| `GET /admin/status` | build, uptime, config version, the plane's own counters and drain state, plus whatever `set_status_source` reports under `extra` |
| `POST /admin/drain` | `202`; leaves the rotation on purpose -- `/ready` answers `503` from here on while the socket stays open |

`/health` and `/ready` split the two questions a supervisor asks: `liveness`
is "is this process alive" and stays `200` even while draining, `readiness` is
"should traffic go here" and turns `503` the moment `drain()` begins. A
deployment therefore wires `/ready` into the load balancer and `/health` into
the restart policy, and a rolling restart stops new traffic before the last
request finishes:

```cpp
admin.set_readiness([&server] {
    return !server.draining(); });  // any own gate
admin.drain(std::chrono::seconds(5));      // /ready answers 503 from here on
```

A signal is not the only way to leave the rotation: `POST /admin/drain` is the same step
asked for over HTTP, and it exists so the two halves of a rolling restart can happen apart --
stop being sent work first, die later. The plane answers `202`, `/ready` starts answering
`503`, and the process keeps serving whoever is still connected until the application decides
to stop. `set_drain_handler` is where that decision lives:

```cpp
admin.set_drain_handler([&](std::chrono::milliseconds grace) {
    std::thread([&server, &reactor, grace] {
        server.shutdown(grace);
        reactor.stop();
    }).detach();
});
```

While the plane is up, `GET /admin/status` says what the process is in one answer -- build,
uptime, the configuration version it serves, its own request and error counters, the audit
ring depth -- with `set_status_source` adding the facts only the application knows
(`{"rpc_inflight":"2","peer":"10.0.0.7"}`).

The plane mutates live traffic settings, so it is closed by default: `start()`
refuses an address outside the loopback interface unless `allow_remote` is set,
and refuses any such address without a credential. A remote bind also needs
encryption: pass a `[tls]` assembly, or set `allow_plaintext_remote` and accept the
logged warning when the network is already trusted. With a credential configured,
`/metrics` and `/admin/*` require `Authorization: Bearer <token>` and answer
`401` with `WWW-Authenticate: Bearer` otherwise; `/health` and `/ready` stay
open so probes need no secret (set `protect_health` to change that).

```cpp
tinyrpc::http::AdminServerOptions admin_options;
admin_options.identities = {
    {"dashboard", {"read-only-token"}, tinyrpc::http::AdminRole::Viewer},
    {"deployer",  {"deploy-token"},    tinyrpc::http::AdminRole::Operator},
    {"oncall",    {"pager-token"},     tinyrpc::http::AdminRole::Admin},
};
admin_options.allow_remote = true;               // bind beyond 127.0.0.1
admin_options.tls = tinyrpc::tls::make_assembly(document, "tls").value();
tinyrpc::http::AdminServer admin(reactor, registry, admin_options);
```

With a `[tls]` assembly the admin plane speaks the record layer through the same
seam every other server uses, so plaintext on that port is refused at the handshake
and a probe has to speak TLS too -- which is what makes `allow_remote` a decision
about who may reach the plane rather than about who may read it.

Hot reload is allowlisted: `log.level`, `circuit_breaker.failure_threshold`,
`circuit_breaker.open_window_ms`, `rate_limiter.rate_per_second`,
`rate_limiter.burst`, `rate_limiter.identity_rate_per_second`,
`rate_limiter.identity_burst`, `rate_limiter.identity_max_keys`,
`load_balancer.failure_threshold` and `load_balancer.isolation_window_ms`. Keys
that would move the listener or change
frame sizing (`server.listen_port`, `server.max_frame_size`,
`server.endpoint`, `rpc.frame_max_size`) are read only and answer `400`, and an
invalid value rejects the entire request instead of applying half of it. The
full contract is in `docs/http_admin_api.md`.

### Who may call the admin plane

One shared secret answers "may anyone call this", not "who called it". The plane
therefore takes a table of identities instead, each with a name, a role and a set
of tokens:

| Role | May do |
| --- | --- |
| `viewer` | `GET /metrics`, `GET /admin/config`, `GET /admin/status`, `GET /admin/audit` |
| `operator` | everything a viewer may, plus `POST /admin/config` |
| `admin` | everything an operator may, plus `POST /admin/drain` |

The split follows the blast radius: reading a latency histogram is not the same
decision as changing a rate limit, and neither is the same decision as taking the
instance out of rotation. A credential that is recognised but too weak answers
`403` with `{"error":"forbidden","identity":…,"role":…,"required":…}` -- a `401`
would suggest rotating a token that is in fact fine.

Two guesses per second against a bearer token is a search, not an accident, so a
source that keeps failing is answered `429` with `Retry-After` until its budget
refills. The bucket is charged only after the comparison fails: a correct secret is
answered even from a source that has been guessing, so a shared egress address can
never lock the operator out. And a mutation has to look like one -- a JSON content
type, an `Origin` that matches `Host`, and `x-tinyrpc-admin` present whenever an
`Origin` is -- because a form-shaped request is a form post from a page, and this
plane has no per-call confirmation to fall back on. There is no switch to turn either
one off; `docs/admin_hardening.md` says why, and what to do behind a proxy.

`AdminServerOptions::auth_token` still works and becomes one identity named
`default` with the `admin` role, so a single-secret deployment reads exactly as it
did. Setting both it and `identities` makes `start()` refuse: one of them would
silently win, and the losing secret would keep working in the operator's head
after it stopped working on the wire.

A rotation is two calls, and never a restart:

```cpp
std::vector<tinyrpc::http::AdminIdentity> table = admin.identities();
tinyrpc::http::AdminToken fresh;             // no aggregate init: AdminToken has constructors
fresh.id = "2026q4";                         // the name this key is known by in the audit trail
fresh.secret = new_read_token;
fresh.expires_at = expires;                  // epoch seconds, 0 = no bound
table[0].tokens.push_back(fresh);            // 1. add, old and new both answer
admin.set_identities(table);
// ... move the clients over ...
table[0].tokens = {fresh};                   // 2. drop the retired secret
admin.set_identities(table);
```

`set_identities` validates before it publishes: a table with a nameless identity,
an identity with no token, a duplicate name or -- the one that matters -- a token
shared by two identities is rejected with `INVALID_ARGUMENT` and the previous
table keeps serving. A token is `AdminToken{id, secret, not_before, expires_at}`,
and the three constructors still take a plain secret, so a table written against
the older shape compiles; the window is what makes a rotation finite, because a
retired key with an `expires_at` stops working on its own instead of on somebody's
memory. A token outside its window fails as `401` -- counted in
`auth_expired_count()`, not charged to the throttle, because an expired key is a
rotation that went wrong -- and `GET /admin/status` lists the token ids and windows
in force while never the secrets, so "which key is still in use" is answerable from
the plane. An audit record names the identity, the token id and the peer instead of
the plane.

### Pushing metrics to a collector

Prometheus scrapes, which means the collector has to reach the process: a batch
job, a server behind a NAT and a short lived worker cannot arrange that.
`include/tinyrpc/metrics/otlp_pusher.hpp` dials the collector instead:

```cpp
tinyrpc::metrics::OtlpMetricsOptions push;
push.path = "/v1/metrics";
push.service_name = "checkout";
auto exporter = std::make_shared<tinyrpc::metrics::OtlpMetricsExporter>(
    "127.0.0.1", 4318, registry, push);
tinyrpc::metrics::OtlpMetricsPusher pusher(exporter);   // one push a minute
pusher.start();
```

The body is an OTLP/JSON `ExportMetricsServiceRequest`, hand written the way the
trace exporter is: counters become a monotonic `Sum` and histograms a `Histogram`,
both with cumulative temporality, and every data point carries the series' labels
as attributes -- so the same registry feeds both the scrape and the push, and the
two agree because they are the same table.

What the encoding does with the awkward parts:

- A counter goes out as `asInt`, a gauge as `asDouble`. A counter converted
  through a double would start rounding at 2^53, and staying exact is free.
- `bucketCounts` is one longer than `explicitBounds` and holds non-cumulative
  counts, which is exactly how the registry stores them; Prometheus wants them
  cumulative and its renderer adds them up.
- int64 fields -- timestamps, counts, sums of counts -- are strings, because a
  JSON number is a double in most parsers and an epoch nanosecond does not survive
  that.
- `startTimeUnixNano` is the moment the exporter started, not the moment the
  series was created: the registry does not track that, and cumulative totals only
  need a start that does not move.
- A measurement can carry the trace that produced it, and then its data point goes
  out with an `exemplars` entry: the trace and span ids as lowercase hex, next to
  the value on the same arm the point uses (`asInt` for a counter's increment,
  `asDouble` otherwise). That is what turns a spike in a latency chart into a
  request you can open.

  ```cpp
  const tinyrpc::metrics::TraceContext context{span.trace_id(), span.span_id()};
  series->observe(handler_seconds, context);   // or add(delta, context), set(v, context)
  ```

  A histogram keeps one exemplar per bucket rather than one for the series, so a
  burst of fast requests cannot evict the slow one an operator would want to open.
  The exemplar carries the measurement, not the series state after it: the seconds
  of one observation, the new value of a gauge, the increment a counter moved by.
  The data point already publishes the running total, and a total on a chart whose
  subject is a rate per second lands nowhere near the line.
  Storage for them is allocated on the first traced measurement, a registry that
  never sees a trace context pays one pointer per series, and an all-zero context
  is refused so nothing links to a trace that was never exported. `RpcServer` does
  this by itself for its latency and queue-time histograms, for the spans its
  sampler kept. Prometheus scrapes are unaffected: exemplars are an OpenMetrics
  feature and the renderer emits Prometheus text.

A failed push is counted and never retried. The next interval carries the next
snapshot, and a cumulative encoding means that snapshot is a complete answer;
retrying would only queue bodies behind a collector that is already not reading.
`pushed_snapshot_count()`, `pushed_sample_count()`, `failed_push_count()` and
`last_status()` are the four numbers an operator alerts on, and the loop's
`stop()` waits for one request in flight rather than abandoning it.

`OtlpMetricsPusher` owns one thread and an interval (`METRICS_PUSH_INTERVAL_MS`,
60 seconds by default). It is not a reactor task and must not be started on one:
the push is a blocking `http::HttpClient` round trip, which is the whole reason
it sits on its own thread.

### HTTP keep-alive

The HTTP server can reuse one TCP connection for several requests: after a
response is written, any remaining bytes in the connection buffer are parsed
for the next request, and incomplete bytes stay buffered until the rest
arrives.

**Negotiation.** Reuse is decided per request, following HTTP/1.x semantics:

- HTTP/1.1 keeps the connection alive by default; a request with
  `Connection: close` closes it after the response.
- HTTP/1.0 closes by default; a request with `Connection: keep-alive` reuses
  the connection.
- The response `Connection` header matches the actual behaviour exactly:
  `keep-alive` when the socket stays open, `close` when it will be shut.

**Idle timeout.** An idle reused connection is closed by a `TimerWheel`
deadline (it is not discovered lazily on the next request). The default is
`HTTP_KEEP_ALIVE_TIMEOUT_SECONDS` (10 s); configure it through
`HttpServer::set_keep_alive_idle_timeout_ms` or
`Options::keep_alive_idle_timeout_ms`.

**Maximum requests per connection.** A connection serves at most
`HTTP_KEEP_ALIVE_MAX_REQUESTS_PER_CONNECTION` requests (default 1000); the
response that reaches the limit carries `Connection: close` and the socket
shuts down afterward. Adjust it with
`HttpServer::set_max_requests_per_connection`.

**Legacy one-shot mode.** `HttpServer::set_keep_alive_enabled(false)` (or
`Options::keep_alive_enabled = false`) restores the previous
one-request-per-connection behaviour: every response carries
`Connection: close` and the socket closes as soon as the response is out.

## HTTP client

`include/tinyrpc/http/http_client.hpp` is a synchronous, blocking HTTP/1.x
client that mirrors the server's transport style: one request owns one
connection, the socket stays non-blocking and every wait is bounded by an
explicit deadline. All failures travel through `Expected<T, ErrorCode>`; the
client never throws.

```cpp
#include <tinyrpc/tinyrpc.hpp>

tinyrpc::http::HttpClient client("127.0.0.1", 9100);

auto health = client.get("/health");
if (!health) {
    // health.error() classifies the failure; see the tables below.
}

const std::string body = R"({"rate_limiter.burst":16})";
auto posted = client.post("/admin/config", body, "application/json");

client.set_header("Authorization", "Bearer token");  // overrides defaults
```

### Supported request and response shapes

- Methods: `get`, `head`, `post`, `put`, `patch`, `del` and `options`, plus
  `request(method_token, target, body, content_type)` for anything else. The token is
  emitted verbatim, so an extension method keeps its own spelling; `OPTIONS *` is sent
  with `client.request(tinyrpc::http::HttpMethod::OPTIONS, "*")`.
- Bodies: a non-empty body writes `Content-Length` and `Content-Type` automatically;
  every method sends the body it was given, so a `GET` with a body is the caller's
  decision rather than something the client strips.
- Headers: caller supplied entries are sent with the request; a custom `Host`,
  `User-Agent`, `Connection` or `Content-Type` entry overrides the matching default and
  is written once. A name that is not an HTTP token, or a value carrying CR/LF, is
  refused with `INVALID_ARGUMENT` instead of reaching the wire (request splitting).
- `Content-Length` supplied by the caller must equal the body length, and a caller
  `Transfer-Encoding` is refused with `INVALID_ARGUMENT`: framing follows the body
  argument, so a second source of the same number can only disagree.
- Response: the status line, headers and the body are parsed into
  `HttpResponseMessage` (`status`, `reason_phrase`, `headers`, `body`), with a
  case-insensitive `header(name)` accessor.
- Framing: `Content-Length` and `Transfer-Encoding: chunked` are both decoded, chunk
  extensions are tolerated and the trailer section is handed back on
  `HttpResponseMessage::trailers`. A `HEAD` answer, and a `204`/`304` answer, carries no
  body by definition even when it advertises a `Content-Length`.
- A response with neither `Content-Length` nor `Transfer-Encoding` is read until the peer
  closes, which is what RFC 9112 says. The socket is gone by the end of that body, so the
  answer is the last one that connection carries.
- A transfer coding other than `chunked`/`identity` (for example `gzip, chunked`) is
  refused with `HTTP_PROTOCOL_UNSUPPORTED`: decoding it is the caller's job, not the
  framing layer's. Interim `1xx` answers (100/102/103) are read and skipped up to
  `HTTP_MAX_INTERIM_RESPONSES`, because the final answer is the only answer.

### Redirects

A `301`, `302`, `303`, `307` or `308` that names a destination is followed by default:
`POST` becomes `GET` for `301`/`302`, every non-`HEAD` method becomes `GET` for `303`,
and `307`/`308` replay the method and body unchanged. The rewrite drops the body, so a
`303` needs no replayable one; a `307`/`308` replays what the call was given.

`HttpClientOptions::follow_redirects` (default `true`) turns following off, and
`max_redirects` (default `HTTP_MAX_REDIRECTS`, 5) bounds the chain. Exceeding it, or
revisiting a target, is `HTTP_TOO_MANY_REDIRECTS`. A `Location` that names another
authority, or an `https://` target, is `HTTP_REDIRECT_CROSS_ORIGIN`: this client is
bound to one `host:port` and does not silently dial another.

### Connection reuse

The client keeps one socket alive between requests when the peer agrees, so a
poll loop against an admin plane costs one handshake instead of one per tick.
Reuse is granted only when the response framing is self delimiting and the
peer did not ask to close (`HTTP/1.1` without `Connection: close`, or
`HTTP/1.0` with `Connection: keep-alive`). `reused_request_count()` reports how
many requests skipped the dial, which is what makes a keep-alive test
assertable rather than timing dependent.

`HttpClientOptions::keep_alive_enabled` (default `true`) turns the reuse off
when a caller wants the old one-request-one-connection behaviour.

### Names and addresses

The host may be a name: it is resolved through the shared `Resolver`, every
candidate that `can_dial` accepts is tried in order, and the last error is
returned when all of them fail. An IPv4 literal skips resolution entirely, so
a literal target behaves exactly as before.

### TLS

Everything that can terminate TLS takes one handle -- `tinyrpc::tls::Assembly` -- and asks it one
question through one entry point, `resolve_tls(assembly, custom, Endpoint)`. The handle is built
from the startup INI's `[tls]` section, or from the section of the caller's choosing when one
process serves more than one peer:

```cpp
const auto assembly = tinyrpc::tls::make_assembly(document, "tls");  // document already parsed
if (!assembly) {
    return assembly.error();  // enabled, and this binary or its provider refuses what it says
}

tinyrpc::http::HttpServer::Options options;
options.tls = assembly.value();                       // every accepted connection

tinyrpc::http::HttpClient client("gateway.internal", 443);
client.set_tls(assembly.value());                     // every dial, including the ones after a drop
```

`enabled = false` is a value, not an absent handle: the surface serves plaintext and `describe()`
still prints the settings the operator wrote, so a startup line and a reload line read the same way
whether or not the record layer is on. `enabled = true` that this binary cannot honour -- a
provider it does not carry, a certificate it cannot read, a hostname the gate rejects -- is an
error out of `make_assembly` and never a downgrade: that silent downgrade is what let
`[tls] enabled = true` serve plaintext, and it is the failure this handle exists to make
impossible.

The older shape still works, as the second source. `HttpClient`'s fourth constructor argument still
takes a `std::shared_ptr<tls::Context>`, `HttpServer::Options::transport_factory` still takes
`tls::make_transport_factory(context)`, and the same is true of the admin plane, the HTTP/2 server,
the mux, the RPC server and the two remaining clients. A surface handed both an assembly and a
context is refused with `INVALID_ARGUMENT` -- a server at construction, a client on its first
dial -- rather than letting one win by order of inspection: both answer "where does the record
layer come from", and a deployment that set both meant one of them.

```cpp
// either the assembly or the context, never both
tinyrpc::http::HttpClient by_context("gateway.internal", 443, HttpClientOptions{}, tls_context);
tinyrpc::http::HttpClient by_assembly("gateway.internal", 443);
by_assembly.set_tls(tinyrpc::tls::make_assembly(document, "tls").value());
```

A client assembly is one peer. SNI (`server_name`), the ALPN list and host verification are baked
into the context the assembly builds, so one assembly serves one (name, protocol) pair; a process
that speaks h1 to one peer and h2 to another carries two `[tls]` sections and two assemblies. The
dial such an assembly accepts therefore has to reach the name it was configured for: `resolve_tls`
resolves the dialed address and that name and accepts the dial when the two answers share an
address, and refuses a name that does not resolve. There is no exemption for an address literal --
a name that cannot be resolved is "could not tell", and that is exactly the answer that would let a
mis-wired assembly dial a stranger.

Server and client TLS remain one code path: `TINYRPC_ENABLE_TLS` is on by default and builds both
the OpenSSL and mbedTLS adapters, and `provider` in the section selects the runtime provider
(`openssl` by default) instead of a build-time switch.

One port, one claimant: `ProtocolMux` owns the socket, so its assembly is the only one that may
claim TLS there. A mux with `tls.enabled()` next to a version server that also has it on is refused
at `start()` and the log names which of the three is on, since two handshakes over one socket is a
configuration that cannot work and would otherwise show up as a timeout.

### Reloading the `[tls]` section

`Assembly::reload(next_settings)` publishes a new snapshot atomically. Connections that have not
started read it -- every accept and every dial asks the assembly again rather than reusing a
decided stream -- while connections already up keep the context they handshook with, because
rekeying a live connection is not what a configuration reload is asked for. Several surfaces may
share one assembly, and a reload through any copy of it reaches all of them: one `[tls]` value
handed to five servers and three clients is one configuration, not eight.

What a reload may change is everything a new handshake can use: certificate chain, private key,
trust, `require_client_certificate`, `verify_peer`, `verify_hostname`, `min_version`, `alpn`
and `server_name`. What it refuses with `INVALID_ARGUMENT` is `enabled`,
`provider` and `role`. Turning the record layer on for new connections while the old ones run in
the clear, restarting under a provider the previous one did not use, or changing which side of the
handshake this is, each leaves the process in a state no configuration file describes; those take a
restart, and a reload that would produce them is rejected instead of half applied.

### Timeouts

`HttpClientOptions` keeps the connect, write and read budgets separate:

| Field | Meaning |
| --- | --- |
| `connect_timeout_ms` | dial deadline; `CONNECTION_TIMEOUT` on expiry |
| `write_timeout_ms` | deadline to send the whole request |
| `read_timeout_ms` | deadline to receive the complete response |

### Error classification

| Error code | Meaning |
| --- | --- |
| `HTTP_CONNECTION_REFUSED` | peer rejected the dial (`ECONNREFUSED`) |
| `CONNECTION_TIMEOUT` | connect or read wait expired |
| `ADDRESS_INVALID` | no dialable address for the target |
| `HTTP_PROTOCOL_UNSUPPORTED` | unknown transfer coding, an interim `1xx` answer, or a `101` upgrade answer |
| `HTTP_TOO_MANY_REDIRECTS` | the chain exceeded `max_redirects` or revisited a target |
| `HTTP_REDIRECT_CROSS_ORIGIN` | `Location` names another authority or an `https://` target |
| `HTTP_PARTIAL_RESPONSE` | peer closed before the declared body arrived |
| `HTTP_MALFORMED_RESPONSE` | status line, headers, `Content-Length` or chunk framing invalid |
| `HTTP_UNSUPPORTED_CONTENT_CODING` | the answer is coded with something this client has no decoder for |
| `IO_ERROR` / `SOCKET_IO_ERROR` | other socket or OS failure |

### Not supported

- HTTP/1.1 upgrades: a `101 Switching Protocols` answer is refused with
  `HTTP_PROTOCOL_UNSUPPORTED`; the client has no handshake to continue with. The server
  side of that handover exists (`HttpServer::Options::upgrade`); the client side stays with
  the streaming client.
- Streamed bodies: `HttpClientOptions::chunked_upload` sends a body chunked, but the body
  is still complete before the call returns. A body produced as it is sent, and the
  replayability rule a streamed `307`/`308` follow would need, are the streaming client's
  business.
- Proxy `CONNECT`: a tunnel through an intermediary is not dialled by this client.

## Compressed HTTP bodies

A response is encoded only when two independent things agree, and that is deliberate: the
handler has to say its bytes are worth compressing, and the listener has to be handed
something to compress them with.

```cpp
HttpServer::Options options;
options.content_coding.encoding = "gzip";                    // the token that goes on the wire
options.content_coding.compressor = gzip_compressor;         // what produces it
options.content_coding.min_body_size = 512;                  // default: HTTP_COMPRESSION_MIN_BODY_SIZE
HttpServer server(reactor, options);
```

```cpp
HttpResponse response;
response.body = render_page();
response.compressible = true;   // off by default, so a handler that writes packed bytes stays out
```

`compressible` is the handler's statement that these bytes are the kind a coding helps: text,
JSON, a protobuf batch. A handler that already writes packed bytes -- an archive, a JPEG, a frame
off the wire -- leaves it false, which is why the flag is opt-in rather than opt-out.

What goes out is decided once per response, before the head is serialized, so `Content-Length`
and `Content-Encoding` always describe the same bytes:

- No coding configured: identity, no header added, byte for byte what the handler wrote.
- The handler did not opt in: identity, whatever the caller asked for.
- The caller advertised this endpoint's coding with a positive quality, the body is at or above
  `min_body_size`, and the bytes are not already entropic (the estimator that guards the RPC path
  recognises compressed containers and low-repeat samples): compressed, carrying
  `Content-Encoding` and `Vary: Accept-Encoding`.
- The caller refused identity and named nothing this endpoint produces: `406 Not Acceptable`.
  When its `Accept-Encoding` lists several codings and one of them is this endpoint's, the request
  is served, not refused.
- The body is under the floor, or the bytes are already packed: identity. Not a 406 -- the caller
  gets its answer, just not encoded.
- The handler already named a `Content-Encoding` or fixed its own `Content-Length`: left exactly as
  written. Both fields are the handler's framing decision; a second coding on top would name two
  layers on one head, and a length taken before it would describe bytes nobody sent.

`Vary` is appended to whatever the handler already wrote, never replaced: a handler's own
`Vary: Origin` is a statement about its answer, and a shared cache reads both.

The client side is one field, because the two halves have to agree:

```cpp
HttpClientOptions options;
options.content_coding.decoders.emplace_back("gzip", gzip_compressor);
HttpClient client(host, port, options);
```

The advertisement is derived from that list, so this client can only ask for what it can read:
the request above carries `Accept-Encoding: gzip`. A response that arrives under a coding with no
decoder here fails the call with `HTTP_UNSUPPORTED_CONTENT_CODING` rather than handing back bytes
labelled plain; a coding it does have a decoder for that refuses the bytes stays `MALFORMED_FRAME`,
which is what the compressor already reports. `Content-Encoding` is removed from the headers handed
back, because those headers now describe the bytes the caller holds, and `Content-Length` goes with
it -- it counted the bytes on the wire, and the body the caller now holds is a different length. The
decoded body is bounded
by `content_coding.max_decoded_body_size` (default `HTTP_MAX_BODY_SIZE`) -- a peer chooses the ratio,
so a decoder that trusted the framing would let one small answer expand into an arbitrary allocation.

Two things this section does not cover. The default is no advertisement at all, not gzip: this
client is header-only, and a default that built a decoder would call the compressor registry's
out-of-line factory from every translation unit that constructs `HttpClientOptions`, which is a link
error for a consumer that includes headers and nothing else. One line turns it on, as above. And
`Http2Server`'s data plane is gRPC -- its handlers answer `GrpcReply`, so it has no plain HTTP body
to encode; gRPC carries its own coding, see [Compressed messages](#compressed-messages).

## HTTP/2 and gRPC interop

`include/tinyrpc/http2/server.hpp` serves gRPC over HTTP/2, so the services an
application already implements are reachable from something that speaks gRPC:
`grpcurl` for a look at what is on a port, Envoy or a service mesh for traffic
management, or any of the language SDKs for a client the native protocol does
not cover.

```cpp
#include <tinyrpc/tinyrpc.hpp>

tinyrpc::DefaultReactor reactor;
tinyrpc::http2::Http2Server grpc(reactor);
grpc.route("/tinyrpc.Echo/Once", [](const tinyrpc::http2::GrpcRequest& request) {
    tinyrpc::http2::GrpcReply reply;
    reply.message = request.message;  // a proto payload travels as opaque bytes
    return reply;
});
grpc.start("0.0.0.0", 9100);
```

The layers are separate files, because each one is worth reading on its own:

- `http2/frame.hpp` -- the nine byte frame header, and the frames the endpoint
  builds or reads: SETTINGS, WINDOW_UPDATE, RST_STREAM, PING, GOAWAY, plus the
  padding and priority prefixes a HEADERS fragment may carry. Pure functions
  over bytes, so the tests drive them without a socket.
- `http2/hpack.hpp` -- header compression, RFC 7541. The decoder is complete:
  all four field representations, the dynamic table with eviction and the size
  update, and Huffman coded strings, which is what makes it able to read a
  grpcurl or Go client's headers. The encoder writes literals without indexing
  and indexes only the static table, so nothing it sends can grow a peer's
  table.
- `http2/grpc.hpp` -- the five byte length prefix, the sixteen gRPC statuses,
  the mapping from `ErrorCode` to one of them, the `grpc-status` /
  `grpc-message` trailer pair, and the `google.rpc.Status` codec behind
  `grpc-status-details-bin`.

A unary call arrives as HEADERS naming `:path` and `content-type:
application/grpc`, one DATA frame with the length prefixed message, and then
END_STREAM. The handler runs once the whole message is in, and the reply is
HEADERS, one (or more) DATA with the length prefixed message, and a trailing
HEADERS carrying `grpc-status`. A call refused before it produces a message
answers Trailers-Only: a single HEADERS frame with both the HTTP status and the
gRPC status and END_STREAM. A request that is not gRPC at all -- the wrong
`content-type` -- gets `415`, because its sender is not reading gRPC statuses.

Flow control is respected in both directions. Every DATA frame the endpoint
consumes returns its window on the stream and on the connection, so a body
larger than the 64 KiB a peer starts with still arrives; a reply larger than
the peer's window is held per stream and released by WINDOW_UPDATE, chunked to
the peer's `SETTINGS_MAX_FRAME_SIZE`. The windows are enforced on the way in
as well: DATA that runs past the connection's receive window or a stream's
closes the connection with `GOAWAY(FLOW_CONTROL_ERROR)`, every WINDOW_UPDATE
is checked before it is added so neither window can be pushed past 2^31-1,
and a `SETTINGS_INITIAL_WINDOW_SIZE` change reaches every open stream as a
checked delta. Both windows start at 65535 bytes and can be changed:
`Options::initial_stream_window_size` is advertised as
`SETTINGS_INITIAL_WINDOW_SIZE`, and `Options::connection_window_size` sets the
connection's window, which SETTINGS has no field for. A header list is bounded by `HTTP2_MAX_HEADER_LIST_SIZE` after
decoding rather than before -- the peer picks the compression ratio, so only
the expanded size means anything.

Two budgets, not one. `HTTP2_MAX_STREAM_BODY_SIZE` (6 MiB) is what one stream
may accumulate in total; `GRPC_MAX_MESSAGE_SIZE` (4 MiB) is what one message may
carry. They are deliberately different values: the stream budget keeps 50% of
headroom over the message budget, so a message at the limit plus its framing
always fits in the stream that carries it, and shrinking the message bound does
not silently move the connection limit. The message bound is enforced twice --
as soon as the five byte prefix declares a length the stream cannot complete,
and again in `dispatch` over the assembled body -- so neither the prefix parser
nor the framing is the only thing between a peer and the handler. A stream whose
total body passes its budget is reset with `ENHANCE_YOUR_CALM`; a declared
message past `GRPC_MAX_MESSAGE_SIZE` is answered Trailers-Only with
`RESOURCE_EXHAUSTED`, and the handler never runs.

A third budget counts frames rather than bytes, because a PING, a SETTINGS,
an empty DATA or a PRIORITY costs more to answer than it costs to send
(RFC 9113 section 10.5). PING, SETTINGS, zero length frames, CONTINUATION and
PRIORITY are each counted per connection over a rolling window
(`HTTP2_FRAME_BUDGET_WINDOW_MS`, 60 seconds; `Options::frame_budget_window_ms`
moves it), and a peer that spends any one of them is closed with
`GOAWAY(ENHANCE_YOUR_CALM)`. Acknowledgements are not counted, since a peer
cannot choose whether to send them.

The frames are held to RFC 9113 rather than to what a cooperative peer sends.
Client stream ids must be odd and increase; a second HEADERS, a DATA or a
WINDOW_UPDATE on an idle stream is `PROTOCOL_ERROR`; DATA after the peer's
END_STREAM is a `STREAM_CLOSED` reset; and the request header list goes through
`http2/headers.hpp`, which rejects a field name with an uppercase byte, a
duplicate pseudo header, a pseudo header after a regular one, a connection
specific header, and a `te` other than `trailers`. `PADDED` is read only
where the frame definitions allow it, on HEADERS and DATA; DATA padding is
stripped before the bytes reach a body, and a padding length longer than its
frame is malformed. A PING or SETTINGS that names a stream, and a PRIORITY
that names itself, are refused as the frame definitions require. A malformed
request is a protocol error rather than a `400`, because its sender is not a
client that can read a status line.

What the handler produces is checked as well. A unary body must be exactly one
message -- shorter or longer than its five byte prefix declares is
`INVALID_ARGUMENT`, and the handler never runs. A handler that throws is
answered `INTERNAL` and counted in `error_count()`; the connection stays
usable, since the failure was the handler's and not the peer's. Reply
metadata that is not a valid header field -- an invalid name, a pseudo header,
a connection specific field, one of the endpoint's own `content-type`,
`content-length`, `grpc-encoding`, `grpc-status` or `grpc-message`, or an
invalid value -- is dropped and counted rather than put on the wire, and
`grpc-message` is percent-encoded as the gRPC wire format asks, bounded to 128
bytes of encoded text.

A connection that neither side says anything on for `Options::idle_timeout_ms`
(60 seconds by default, zero to keep it open) is closed. The endpoint sweeps its
connections once per `TIMER_WHEEL_TICK_MS` against the timestamp of the last byte
it moved, which is what stops a client that vanished from holding a slot for the
life of the process.

Leaving is a frame, not a close. `Http2Server::drain(grace)` unregisters the
listener and sends `GOAWAY` on every live connection naming the last stream this
endpoint will answer, so a peer learns both that the endpoint is going and which
of the calls it already sent may be moved elsewhere. The reply held by flow
control and the body still arriving are then allowed to finish: `drain()` waits,
up to `grace`, for `open_stream_count()` to reach zero and logs what it could
not. A stream opened above the id the `GOAWAY` named is answered
`RST_STREAM(REFUSED_STREAM)` -- the code that says the call never ran -- rather
than half served, and the sockets themselves stay for `stop()`, the same
division `HttpServer::drain()` makes.

```cpp
grpc.drain(std::chrono::seconds(5));   // GOAWAY, then wait for the calls in flight
reactor.stop();
grpc.stop();                           // the sockets
```

Handlers run on the reactor thread and must not block: the endpoint is a bridge
onto work that is already in the process, not a queue. Three things it
deliberately does not do, each of which would be its own piece of work:

- Streaming RPCs. One message in, one message out. Server and bidi streaming
  need the handler signature to be a stream, not a call.
- gRPC-Web and the plain GET probe a `grpcurl -plaintext` sends, which is a
  different framing in front of the same handlers.

Health checking and reflection are not on that list: `grpc.health.v1.Health/Check` is a unary
call, so it is served, `Health/Watch` is a server stream that carries the status a probe asks for
and then one answer per change, and `grpc.reflection.v1(alpha).ServerReflection` is answered one
message at a time, which is the exchange grpcurl and grpc-go actually send (see
[Well-known services](#well-known-services) and [Reflection](#reflection)).

### Compressed messages

Compression is off until an endpoint is handed one encoding, because a name and an
implementation have to agree or neither means anything:

```cpp
Http2Server::Options options;
options.grpc_compression.encoding = "gzip";                 // what goes on the wire
options.grpc_compression.compressor = gzip_compressor;      // what decodes and encodes it
Http2Server grpc(reactor, options);
```

Both fields or neither: a name with no compressor, a compressor with no name, and the name
`identity` are all refused by `start()`, so a deployment either speaks an encoding or does not
claim to.

With one attached, a request whose five byte prefix says compressed is decoded with
`grpc-encoding` before the handler runs. The two budget halves are enforced separately: the
prefix's length, which for a compressed message counts the compressed bytes, must fit
`GRPC_MAX_MESSAGE_SIZE`, and the block must not expand past it either -- the first is what a
peer may send, the second what it may make this process allocate. A request that names an
encoding the endpoint does not speak is `UNIMPLEMENTED`; one whose prefix says compressed and
names no encoding at all is `INVALID_ARGUMENT`; a block that expands past the limit is
`RESOURCE_EXHAUSTED`, and one that is not a valid block at all is `INTERNAL`. A plain message
is still a plain message whatever `grpc-encoding` announces, so a peer may name an encoding and
send one message compressed and the next one not.

Replies follow the caller: `grpc-accept-encoding` lists what it can decode (or `*`), and the
reply is compressed only when the encoding is in that list, the message is at least
`RPC_COMPRESSION_MIN_PAYLOAD_SIZE` bytes, and the compressor succeeds. The flag in the prefix
and the `grpc-encoding` header are written together, so a caller never sees a compressed block
it was not told about. A caller that never sends the header -- including every client this
build ships -- keeps receiving byte for byte the plain reply it received before compression
existed, and a compressor that fails turns into an identity reply rather than a failed call,
counted in `error_count()`.

LZ4 and zstd, which the frame codec also speaks, are deliberately not exposed here: gRPC
defines `identity` and `gzip`, and a `grpc-encoding` a foreign client has never heard of is
worse than no compression at all.

### A status with details

`grpc-message` carries one sentence. The richer status a real service sends -- a retry hint, a
field violation, a `BadRequest` naming the argument -- lives in `grpc-status-details-bin`, which
is a base64 encoded `google.rpc.Status` message. An endpoint now writes it:

```cpp
GrpcReply reply;
reply.status = GrpcStatus::PermissionDenied;
reply.status_message = "the quota is spent";
reply.status_details.push_back({"type.googleapis.com/google.rpc.RetryInfo",
                                std::string("\x0A\x02\x08\x3C", 4)});  // retry_delay
```

The detail is a `type_url` and the serialized message it names; this module never looks inside
`value`, because the point of `Any` is that it does not have to. What it does build is the
`google.rpc.Status` wrapper -- the code, the message, and the repeated `Any` -- rendered into the
trailer pair, and it puts the same text in the Status's message field that it puts in
`grpc-message`, so a caller that reads either field reads the same sentence rather than two
sentences that are supposed to match.

It goes out in both reply shapes: the trailing HEADERS of a reply that carries a message, and the
single HEADERS of a Trailers-Only reply. A status that would exceed `GRPC_STATUS_DETAILS_MAX_BYTES`
(4096) or `GRPC_STATUS_DETAILS_MAX_ENTRIES` (16) is dropped whole, with a warning and an
`error_count()`, and the status itself still arrives -- a truncated protobuf would be worse than
no details, because a caller would read half of it and believe the half. Details are optional in
both directions: a handler that sets none writes no trailer at all, and a reply without one reads
exactly as it did before.

The client parses the trailer into `CallResult::status_details` and keeps the raw trailer in
`trailers` as well, so a caller with its own protobuf runtime can decode the same bytes against
its own descriptor pool. A value that is not base64, not a `google.rpc.Status`, or that names a
code outside the sixteen the protocol defines fails the call with the reader's error rather than
being dropped: what arrives here was sent deliberately, and half-understanding it silently is how
a caller ends up acting on a status it never got.

### One port for both versions

`include/tinyrpc/http/protocol_mux.hpp` answers HTTP/1 and HTTP/2 on the same
listener, so an existing HTTP/1 port can gain a gRPC endpoint without a second
port number, a second certificate or a proxy in between.

```cpp
#include <tinyrpc/tinyrpc.hpp>

tinyrpc::http::ProtocolMux mux(reactor);
mux.use_http1(http);   // an http::HttpServer
mux.use_http2(grpc);   // an http2::Http2Server
mux.start("0.0.0.0", 9100);
```

Behind TLS the decision is ALPN: the peer that offers `h2` gets HTTP/2, the one
that offers `http/1.1` gets HTTP/1, and a peer that agrees on neither is closed
before it can send anything. In plaintext there is nothing to negotiate, so the
first four bytes decide: `PRI ` is the HTTP/2 connection preface, anything else
is HTTP/1. A connection that has not decided within
`Options::decision_timeout_ms` is dropped, which is what keeps a port that waits
for a handshake from holding descriptors for a peer that never starts one.
`http1_connection_count()`, `http2_connection_count()` and
`refused_connection_count()` report how the split actually fell, in the same
`..._count()` shape the two servers use.

Neither server is constructed differently for this: `HttpServer::prepare()` and
`Http2Server::prepare()` open the pieces a server needs before it owns a socket
(timing wheel, idle clock), `adopt(transport, preloaded)` takes a connection
whose first bytes are already read -- only an accepted connection takes the
transport, so a refusal can roll back `http1_connection_count()` /
`refused_connection_count()` before the socket closes -- and `feed()` pushes those
bytes into the parser. That is the whole seam -- the mux reads four bytes, hands them back to
whichever server owns the connection, and gets out of the way.

ALPN had to become visible first. `tls::Session::negotiated_alpn()` reports what
the handshake agreed on and `Transport::negotiated_protocol()` reports it for a
connection. The unreleased TLS provider ABI remains a single shape -- version 3,
with `negotiated_alpn` and the session material calls appended before anything
shipped, so appending costs no new number; the loader requires exact `abi_version`
equality and has no legacy descriptor fallback.

### A gRPC client

`include/tinyrpc/http2/client.hpp` is the other direction: a synchronous client
for the same endpoint, for the tests and tooling that would otherwise need a
`grpcurl` on the box.

```cpp
tinyrpc::http2::Client client;
client.connect("127.0.0.1", 9100);
const auto result = client.unary("/tinyrpc.Echo/Once", tinyrpc::BufferView(payload));
if (result && result.value().status == tinyrpc::http2::GrpcStatus::Ok) {
    consume(result.value().message);
}
```

It exchanges the preface and SETTINGS itself, splits a request body to
`min(stream window, connection window, peer max frame size)` and waits for
WINDOW_UPDATE when a window is empty, returns the window for every DATA frame it
consumes, and reads `grpc-status` / `grpc-message` from the trailers or from a
Trailers-Only reply alike. A response header block split across CONTINUATION frames is
reassembled before it is decoded, DATA padding is stripped from the reply body, and
`grpc-message` is decoded from its percent encoding, so the client reads what a gRPC
server sends the way grpc-go would, and `grpc-status-details-bin` is base64 decoded
into `CallResult::status_details` while the raw trailer stays in `trailers`. `set_tls(assembly)` -- or `use_tls(context)` with a
context handed over directly -- puts it behind a handshake: `connect()`
drives that handshake to completion before it writes the preface, and refuses a negotiated
protocol other than `h2` with `TLS_ALPN_MISMATCH` (`ClientOptions::metrics` counts it, one
count and one warning per connection). `negotiated_protocol()` says what ALPN agreed on. Two
limits are deliberate:
calls are made one at a time rather than multiplexed onto the connection, and
there is no streaming -- both are the server side's gaps as well, and a client
that pretended otherwise would only move them. A reply larger than
`ClientOptions::max_message_size` fails the call with `LIMIT_EXCEEDED` instead of
growing the buffer.

The deadline and the compression travel with the request.
`unary(path, message, timeout_ms)` writes `grpc-timeout` from the budget it was given -- a
whole number of seconds as `NS`, anything else as `Nm`, so the unit never rounds the
budget up -- and `ClientOptions::accept_encodings` becomes the `grpc-accept-encoding`
list. A reply that arrives compressed is decoded only when the `grpc-encoding` it names is
one of those entries: the flag in the five byte prefix is not on its own an invitation, and
a name this client never advertised fails the call with `GRPC_INVALID_MESSAGE` rather than
handing the caller a block it did not agree to. The flag itself is read strictly: 0 is a
message as it was written and 1 is a compressed one, so any other byte is a malformed message
and fails the same way, instead of being taken as "compressed" and sent looking for a decoder.
`ClientOptions::request_compressor` and
`request_encoding` are what compress the request; they are injected rather than looked up
in the registry, so the header stays usable in a build that carries no compressor. A message
of zero bytes is the one thing left uncompressed: every compressor here refuses an empty
input, a block carrying nothing but the coding's own header would only grow it, and the flag
in the prefix -- not the header -- is what a peer reads per message.

### A gRPC client facade

`include/tinyrpc/rpc/grpc_client.hpp` is the mirror of `GrpcBridge`: two names instead of a path,
the same rules about what a caller may say, and an answer that keeps both vocabularies.

```cpp
tinyrpc::http2::Client transport;
transport.connect("127.0.0.1", 9100);
tinyrpc::rpc::GrpcClient client(transport);

tinyrpc::rpc::GrpcCallOptions options;
options.timeout_ms = 500;
options.auth_token = token;
const auto answered = client.call("tinyrpc.Echo", "Once", tinyrpc::BufferView(payload), options);
if (!answered) {
    log(tinyrpc::rpc::to_string(answered.error()));  // INTERNAL_ERROR (gRPC FAILED_PRECONDITION): ...
}
```

It borrows an `http2::Client` rather than owning a connection, so reconnect policy stays in one
place. `GrpcCallOptions::metadata` is a `PeerMetadata`, which means the caller's headers meet the
same filter a peer's do on the server side: a pseudo header, a connection specific field or a
`grpc-*` one never reaches the wire, and a second `grpc-timeout` cannot be smuggled past the
deadline the call was given. `auth_token` becomes `authorization: Bearer <token>`, the shape
`GrpcBridge` reads.

A refusal is an answer, so it is not flattened into a transport error. `GrpcFailure::code` is what
the rest of the framework acts on -- a breaker votes on it, a retry policy reads it -- and
`GrpcFailure::status` is what the peer actually said. The two are not in bijection:
`FAILED_PRECONDITION`, `ABORTED` and `DATA_LOSS` have no `ErrorCode` of their own and land on
`INTERNAL_ERROR`. Keeping the status beside the code is what makes those three tell apart in a log,
and `to_string(GrpcFailure)` prints both -- `INTERNAL_ERROR (gRPC ABORTED): concurrent update`.
Every status the server side can produce round trips through the pair, which is what
`GrpcStatusMappingTest` pins.

`scripts/grpc_interop.sh` drives this facade against a grpc-go endpoint
(`tools/grpc_interop/goserver`). It is the only leg in this tree where what the library writes is
read by something that does not share its decoder -- a head block only our own HPACK reader
tolerates, or a `grpc-timeout` in a unit nobody else uses, would pass every other leg.

### Reading a call before its stream ends

`route()` runs a handler when the caller half-closes, because a unary call is over when the caller
says it is. That is the wrong moment for a route whose caller never half-closes: a reflection
client sends one message and waits, and an endpoint that insists on END_STREAM answers nothing
until the connection goes idle. `route_after_first_message()` is the same route with an earlier
trigger -- one complete message on the wire, not the end of the stream:

```cpp
grpc.route_after_first_message("/grpc.reflection.v1.ServerReflection/ServerReflectionInfo",
                               reflection_handler);
EXPECT_TRUE(grpc.answers_on_first_message("/grpc.reflection.v1.ServerReflection/ServerReflectionInfo"));
```

The message is complete when the bytes the five byte prefix declared have arrived, so a handler
registered this way runs on a whole message and never on a partial one. `dispatch` is still the
only place the handler runs, and it runs once per stream: a stream that was answered early ignores
the DATA that follows, and a second message on the same stream does not call the handler again.
That is the same guarantee a `route()` gives, only earlier, and it is why a route that wants the
whole body -- decompression past a limit, a body read as a sequence of messages -- keeps using
`route()`.

Only routes that ask for it are looked up this way; `answers_on_first_message()` answers for a
path that is registered that way and for no other, so a service name derived from the route table
is unaffected. `scripts/grpc_interop.sh` is what keeps this honest: grpcurl and grpc-go are the
clients that wait, and both legs fail if the answer comes at the idle timeout instead of at the
message.

### Well-known services

Two services every gRPC client asks for before it asks for anything else live in
`include/tinyrpc/http2/grpc_wellknown.hpp`. One is served, the other is honestly refused.

`grpc.health.v1.Health/Check` is a unary call, so it is a route like any other and the file is a
small table in front of it:

```cpp
tinyrpc::http2::GrpcHealth health;
health.set_status("", tinyrpc::http2::HealthStatus::Serving);      // the whole server
health.set_status("orders", tinyrpc::http2::HealthStatus::NotServing);
health.attach(grpc);        // /grpc.health.v1.Health/Check
```

Two statuses exist because the two questions are different. The empty service name is the
server's own health, and the answer to it is a claim this object can keep: it is only reachable
while the endpoint is up and answering, so an unset empty name answers `SERVING`. A named service
nobody registered answers `NOT_FOUND`, which is what the protocol asks for and what a load
balancer reads as "do not send me here"; a deployment that never registers its services
therefore fails closed rather than claiming health it cannot check. A table entry is bounded by
`GRPC_HEALTH_MAX_SERVICES` and a name by `GRPC_HEALTH_MAX_SERVICE_NAME`, and a name past either
is refused rather than truncated into a different service. The object has to outlive the
endpoint, because the route holds it.

A drain is the one fact the table learns by itself. `attach` registers a drain observer --
`Http2Server::add_drain_observer`, run on the reactor thread before the listener is unregistered
-- which writes `NOT_SERVING` for the empty name: the endpoint is still finishing the calls it has
and will take no new ones, and a load balancer told that first has somewhere else to send the next
request. Per-service entries stay as the deployment set them, and the reactor thread is the safe
thread to write from, since it is where the handlers run.

The request and response are spelled out by hand, like `google.rpc.Status` in `http2/grpc.hpp`:
`HealthCheckRequest` is one optional string and `HealthCheckResponse` is one enum, which is four
bytes of encoder against a protobuf runtime this tree does not carry. A request with a field the
message does not have is `INVALID_ARGUMENT` rather than a `SERVING` answer to something the
endpoint did not understand.

`Health/Watch` is server streaming: one request names the service, the answer for it follows, and
another follows on every change until the caller goes away -- a drain reaches a load balancer on
the connection it is already using, without a poll or a reconnect. A status re-asserted unchanged
sends nothing, and a name nobody registered is `NOT_FOUND`, the same answer `Check` gives it. Like
every streaming route it needs the endpoint's handler pool; without one the endpoint answers
`INTERNAL` and says why.

### Reflection

`grpc.reflection.v1alpha.ServerReflection` and its `v1` successor live in
`include/tinyrpc/http2/grpc_reflection.hpp` (the messages) and
`include/tinyrpc/http2/grpc_reflection_service.hpp` (the answer). Attaching it is one call:

```cpp
tinyrpc::http2::GrpcReflection reflection(&grpc);
reflection.add_service("tinyrpc.Behind.A.Gateway");   // if a prefix route serves it
reflection.attach(grpc);                              // both protocol versions
```

The service list is what the route table implies: a gRPC path is `/package.Service/Method`, so
the part between the first two slashes is a service this endpoint answers for. `/healthz` is not
a service and is not listed, the endpoint's own reflection service is listed -- a client that
asks is asking a service that exists -- and a service a gateway installed as one prefix route is
named by `add_service()`, because a prefix route is the gateway's to describe. The list is sorted
and deduplicated, so a client comparing two answers is comparing sets rather than the order routes
were registered in.

One message per stream, answered as soon as it arrives. A reflection client opens the stream,
sends one `ServerReflectionRequest` and then **waits**: grpcurl and grpc-go both keep the stream
open, because the protocol lets them ask more than once, so the half-close this endpoint would
otherwise wait for never comes. The route is therefore registered with
`route_after_first_message()` rather than `route()`, and the endpoint answers the moment one
complete message is in -- see
[Reading a call before its stream ends](#reading-a-call-before-its-stream-ends).
A client that does send a second question on the same stream gets the first answer and an end of
stream, which is a shape it already has to handle -- and the moment #121 lands a stream-shaped
handler, this is the service that grows a loop instead of a single pass.

An error is inside the answer, not in the status: a query this server cannot answer comes back as
`ServerReflectionResponse.error_response` with a gRPC code and a sentence, because that is where
the protocol puts it and a client reads it without confusing it with a broken call. A request that
asks no question at all -- only a `host` -- fails the call with `INVALID_ARGUMENT`, and one that
asks two questions at once does the same: the message has one `oneof`, and a reply that tried to
answer both would be attributable to neither.

The service list is enough for `grpcurl list`. Calling a method by name needs the file that
declares it, and that is registered, not inferred: `add_file()` takes the serialized
`FileDescriptorProto` a deployment already generates, and the bytes go back out exactly as they
came in.

```cpp
reflection.add_file("echo.proto", descriptor_bytes);   // protoc --descriptor_set_out wrote these
```

Registering a file also indexes the names inside it -- the package-qualified messages, enums,
services and service methods -- so `file_containing_symbol` is a map lookup rather than a scan of
every file, and `grpcurl describe tinyrpc.Echo.Once` resolves to the file that declared it. Only
the file's own top-level names are indexed: a nested type is reachable through the name its
enclosing message carries, and a client that wants one starts from a symbol it saw in a
descriptor. Reading the file also picks up its `dependency` list, and `file_by_filename` and
`file_containing_symbol` answer with the dependencies first, so a client that indexes in order has
the types before the file that imports them. A dependency the deployment never registered is left
out rather than invented; the alternative would be refusing the whole answer for a file the client
may not need.

`NotFound` for a file or a symbol this endpoint does not describe, `Unimplemented` for the two
extension queries: protobuf extensions are not modeled in this tree, and answering `NotFound`
there would read as a symbol the deployment forgot. The table is bounded -- by file count, by file
size, by indexed symbols -- and past a bound `add_file()` returns false rather than storing
something it has only half indexed. Registering a name twice replaces it and drops the names the
old bytes declared, which is what a rebuild expects and what keeps a renamed method from resolving
to bytes that no longer declare it.

The bytes are trusted only as far as the framing goes: a descriptor whose lengths overrun its own
body is refused at `add_file()`, since a file that cannot be read is one whose symbols would be
indexed wrong. Nothing else in it is interpreted -- no options, no field types, no nested
messages -- so a descriptor set this layer accepts is one a protobuf runtime in the client will
parse the same way.

### Reaching the services `RpcServer` already has

The endpoint above takes explicit routes. `include/tinyrpc/rpc/grpc_bridge.hpp`
instead attaches to an `RpcServer` and resolves `:path` to a registered service,
so the gRPC surface is the same handler table as the native protocol:

```cpp
tinyrpc::rpc::GrpcBridge bridge(rpc_server);   // outlives the endpoint
bridge.attach(grpc_endpoint);                 // one route, "/" prefix
```

`/pkg.Service/Method` is split at its last slash into the service name and the
method, and the call enters `RpcServer::invoke_unary`, which runs the same
interceptor chain as a native call -- `authorization: Bearer <token>` and
`x-tinyrpc-token` land in `metadata.auth_token`, so an authorization interceptor
does not need to know which protocol the request came in on. An `ErrorCode` from
the chain is mapped to its gRPC status. A service whose handler completes on a
worker thread cannot be waited for by a caller on the reactor, so the bridge
answers `UNIMPLEMENTED` for an asynchronous unary service rather than blocking
the reactor; that is a contract, not a fallback. A streaming method is a
different answer: it is handed to the RPC worker pool through
`GrpcBridge::serve()`, the endpoint stops being the owner of when the stream ends
(`GrpcStream::adopt()`), and the shape the route declared is what the transport
holds it to -- see
[rpc_usage.md](rpc_usage.md#serving-grpc-streaming-methods).

#### The caller's own headers, in and out

The two credential headers are not the only thing a gRPC caller sends. A tracing
id, a tenant, a request id: `include/tinyrpc/rpc/peer_metadata.hpp` carries them
as `rpc::PeerMetadata` on the call, and a link reads them from the context it
already has:

```cpp
tinyrpc::rpc::Interceptor link = [](tinyrpc::rpc::CallContext& context,
                                    const tinyrpc::rpc::Next& next) {
    const std::string_view request_id = context.peer_metadata().get("x-request-id");
    // ...
    return next();
};
```

A handler written against `(method, request bytes)` has no context parameter, so
the chain publishes the call it is running as `rpc::current_call()`. Inside a
handler it answers with the call being served; outside one, and in work the chain
has deferred (an asynchronous service's handler runs later, on a worker), it is
null. Nothing has to be threaded through a signature that every service shares.

```cpp
tinyrpc::Expected<tinyrpc::Buffer> echo(std::string_view, tinyrpc::BufferView request) {
    const tinyrpc::rpc::CallContext* call = tinyrpc::rpc::current_call();
    if (call != nullptr) {
        // Whatever this call wants the peer to see, in the reply's header block.
        (void)call->reply_metadata()->set("x-tinyrpc-shard", "7");
    }
    // ...
}
```

Both directions are bounded and filtered where they are taken, not where they are
used: at most `GRPC_METADATA_MAX_ENTRIES` entries and `GRPC_METADATA_MAX_BYTES` on
the request side, `GRPC_REPLY_METADATA_MAX_ENTRIES` / `GRPC_REPLY_METADATA_MAX_BYTES`
on the reply side, an oversized entry dropped rather than cropped, and the fields
the protocol owns (`grpc-*`, the pseudo headers, the connection-specific ones,
`content-type`, the two credentials) never part of the view at all. A refused
`set()` answers `false` and leaves the call alone.

None of this travels in `codec::FrameMetadata`. That struct is the RPC metadata
block, a wire contract shared with every other language binding; HTTP/2 headers
exist only while a gRPC call is being carried, so they travel beside the call.
`RpcServer::invoke_unary` takes both ends of that channel as one `CallHeaders`, and
a transport without a header block passes neither.
