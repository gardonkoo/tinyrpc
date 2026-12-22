# HTTP admin API

The admin server is a small HTTP/1.0 endpoint served by its own reactor. It is
meant for local health probes, Prometheus scraping and runtime tuning of the
non-critical knobs. It is not a general purpose web server: one request per
connection, `GET`/`POST` only, 8 KiB of headers and 64 KiB of body.

Enable it next to an `RpcServer`:

```cpp
tinyrpc::metrics::Registry registry;
tinyrpc::http::AdminServer admin(reactor, registry);
admin.set_metrics_refresher([&server](tinyrpc::metrics::Registry& target) {
    server.publish_metrics(target);
});
server.set_metrics(&registry);
admin.start("127.0.0.1", 9100);
```

## Exposure and authentication

The plane reads live configuration and writes the parameters that shape traffic,
so it is closed by default:

- `start()` accepts the loopback interface (`127.0.0.0/8`, `::1`, `localhost`)
  without any further configuration, and answers every route.
- Any other address needs `AdminServerOptions::allow_remote`, and that flag is
  only honoured together with at least one identity (or a non-empty
  `auth_token`).
  Either condition missing makes `start()` fail with `INVALID_ARGUMENT` instead of
  opening an unauthenticated admin port.
- A credential is a table of identities, each with a name, a role and one or
  more tokens. `/metrics` and every `/admin/*` route require
  `Authorization: Bearer <token>`. A missing, malformed or unrecognised
  credential answers `401` with `WWW-Authenticate: Bearer` and an
  `{"error":"unauthorized"}` body, and the refused request has no side effect.
  The scheme name is matched case insensitively, the token is not, and the token
  comparison does not exit on the first differing byte.
- A recognised credential whose role is too weak answers `403` with
  `{"error":"forbidden","identity":<name>,"role":<held>,"required":<needed>}`.
  The two answers are deliberately different: `401` says the secret is wrong,
  `403` says the request is, and only one of them is worth rotating a token over.
- A failed attempt is charged against two buckets — one keyed on the source address
  of the connection, one shared by the whole plane — and once its budget is spent
  the answer becomes `429` with `Retry-After: 1`
  (`ADMIN_AUTH_RETRY_AFTER_SECONDS`) and `{"error":"too_many_requests"}`. A
  distinct status because the client's next move differs: `401` means the secret is
  wrong, `429` means stop and wait. The charge happens after the comparison and
  never before it, so a bucket that guessing armed cannot refuse a correct token.
  `auth_failure_count()` counts rejected attempts, `auth_throttled_count()` the ones
  answered `429`, and `auth_expired_count()` the valid-but-unusable ones described
  below.
- A mutation has to look like a client rather than like a page. Three rules, and no
  switch to turn them off: a form content type (`text/plain`,
  `application/x-www-form-urlencoded`, `multipart/form-data`) is `415` with
  `{"error":"unsupported_media_type","required":"application/json"}`; an `Origin`
  that disagrees with the `Host` it reached is `403 {"error":"cross_origin"}`; and a
  request that carries an `Origin` without the custom header is
  `403 {"error":"missing_csrf_header","header":"x-tinyrpc-admin"}`. The check is the
  last step of authorisation, so a stranger's cross-site POST is still `401` and
  every mutation, including one added later, inherits it. A client with no `Origin`
  (curl, a supervisor, an ops script) is unaffected.
- `/health` stays public because its answer is a constant and probes usually have
  no credentials. `AdminServerOptions::protect_health` puts it behind a
  credential too.

| Role | Routes |
| --- | --- |
| `viewer` | `GET /metrics`, `GET /admin/config`, `GET /admin/status`, `GET /admin/audit` |
| `operator` | the above, plus `POST /admin/config`, `POST /admin/tls/reload` |
| `admin` | the above, plus `POST /admin/drain` |

```cpp
tinyrpc::http::AdminServerOptions options;
options.identities = {
    {"dashboard", {"read-only-token"}, tinyrpc::http::AdminRole::Viewer},
    {"deployer",  {"deploy-token"},    tinyrpc::http::AdminRole::Operator},
    {"oncall",    {"pager-token"},     tinyrpc::http::AdminRole::Admin},
};
options.allow_remote = true;                     // e.g. bind 0.0.0.0:9100
options.protect_health = true;                   // optional
tinyrpc::http::AdminServer admin(reactor, registry, options);
```

`AdminServerOptions::auth_token` remains as shorthand for a deployment with one
caller: it becomes an identity named `default` with the `admin` role. Setting it
together with `identities` makes `start()` fail with `INVALID_ARGUMENT`, because
one of the two would silently win.

`set_identities()` replaces the whole table, which is how a token is rotated:
publish the new secret next to the old one, move the clients over, then publish
the table without the old one. No restart, and no window in which a client that
is mid-deploy cannot authenticate. The new table is validated before it is
published -- names must be unique and non-empty, every identity needs at least one
token, and no token may appear twice, since a secret that resolves to two roles is
ambiguous. A refused rotation leaves the previous table serving.

A token is `AdminToken{id, secret, not_before, expires_at}`: the two instants are
epoch seconds and `0` means "no bound on that side", and the constructors still take
a plain secret, so a table written against the older shape compiles unchanged. `id`
is the label the token is known by in logs, in the audit trail and on the status
page; it must be unique inside its identity and no longer than
`ADMIN_MAX_TOKEN_ID_LENGTH` (64). A token presented outside its window fails like any
other bad credential — `401`, never a distinct status, so a caller cannot learn that a
secret it guessed is real but expired — and that refusal is counted in
`auth_expired_count()` and **not** charged to the throttle, because a key that just
expired is a rotation that went wrong, not a guess. The window is read against the
wall clock: "valid until the end of the quarter" is a calendar fact, so a clock that
steps backwards extends a token by the size of the step rather than a token that never
expires because the host rebooted.

Limits: `ADMIN_MAX_IDENTITIES` (32), `ADMIN_MAX_TOKENS_PER_IDENTITY` (4),
`ADMIN_MAX_IDENTITY_NAME_LENGTH` (64), `ADMIN_MAX_TOKEN_LENGTH` (512) and
`ADMIN_MAX_TOKEN_ID_LENGTH` (64). `GET /admin/status` reports each identity's name,
role, token ids and windows; the secrets themselves are never rendered anywhere, and an
audit record names the identity and the token id that acted.

## Routes

### `GET /health`

Returns `200` with the body `ok` and `text/plain`. Useful for liveness probes.

### `GET /metrics`

Renders the registry in Prometheus text exposition format
(`text/plain; version=0.0.4`). The `set_metrics_refresher` callback runs before
rendering, so gauges derived from live server state (active connections,
reactor count, service count) are recomputed on every scrape.

Counters exported by `RpcServer::set_metrics`:

| Metric | Type | Labels | Meaning |
| --- | --- | --- | --- |
| `tinyrpc_rpc_requests_total` | counter | `endpoint` | Unary request frames received |
| `tinyrpc_rpc_failures_total` | counter | `endpoint` | Frames answered with a non-OK status |
| `tinyrpc_rpc_method_requests_total` | counter | `service`, `method` | Requests per registered service and method |
| `tinyrpc_rpc_status_total` | counter | `endpoint`, `status` | Responses by final `RpcStatus` (`ok`, `method_not_found`, `overloaded`, ...) |
| `tinyrpc_rpc_accept_divergence_total` | counter | `outcome` | Accepted connections whose score based placement agreed with (`agree`) or differed from (`diverged`) round robin; published as deltas, and empty unless the server runs in `shadow` or `weighted` accept mode |

The HTTP/2 endpoint and client publish what they refused:
`tinyrpc_tls_alpn_rejections_total{side,protocol}` counts TLS handshakes whose negotiated
ALPN the endpoint does not speak. `side` is `client` or `server`, so one scrape covers a
deployment that runs both, and `protocol` is what the handshake actually settled on. Wire it
with `Http2Server::set_metrics` or `ClientOptions::metrics`; a refusal also writes one warning
that names the protocol, whether or not a registry is attached.

Histograms exported by `RpcServer::set_metrics`:

| Metric | Type | Labels | Meaning |
| --- | --- | --- | --- |
| `tinyrpc_rpc_endpoint_handler_seconds` | histogram | `endpoint` | Handler latency per listener |
| `tinyrpc_rpc_queue_seconds` | histogram | `endpoint` | Time an async request waited for a worker thread |
| `tinyrpc_rpc_handler_seconds` | histogram | `service`, `method` | Handler latency in seconds (excludes framing and socket work) |

`endpoint` is the `host:port` the listener was bound to, so two servers in one
process, or one server and one separate admin-only deployment, do not collide in
an aggregated scrape. The per method families do not carry it: `endpoints *
methods` series is unbounded in practice, which is why the per listener latency
slice is its own histogram instead. Every reactor of one server answers on the
same address, so `endpoint` cannot tell them apart; the per reactor split comes
from `tinyrpc_server_reactor_load`, which carries a `reactor` index as well.

`tinyrpc_rpc_queue_seconds` has a sample only for async requests: it times the
wait between the frame being submitted to the worker pool and a worker picking it
up. Handler latency on that path starts at the same moment, so the two
histograms add up to the full time a caller waited for the reply.

The histograms use the registry's default bounds (`kDefaultHistogramBounds`, one
microsecond to five seconds) and emit cumulative `_bucket{le="..."}`, `_sum` and
`_count` series. P99 can be derived from the bucket counts; there is no
per-request tag, so cardinality stays bounded by the number of registered methods
and statuses.

Two limits keep a peer from choosing how much of the registry it occupies:

- a request for an unregistered service is counted only by
  `tinyrpc_rpc_status_total{status="service_not_found"}`; the service name never
  becomes a label value;
- per (service, method) series are capped per reactor at
  `SERVER_MAX_METHOD_METRIC_COUNT`, after which further method names only count
  towards the status counter.

Gauges exported by `RpcServer::publish_metrics`:

| Metric | Type | Labels | Meaning |
| --- | --- | --- | --- |
| `tinyrpc_server_endpoint_active_connections` | gauge | `endpoint` | Live connections per listener |
| `tinyrpc_server_active_connections` | gauge | none | Live connections across all reactors |
| `tinyrpc_server_reactors` | gauge | none | Reactor threads in the pool |
| `tinyrpc_server_reactor_load` | gauge | `endpoint`, `reactor` | Connections plus `RPC_ACCEPT_STREAM_WEIGHT` live streams: the cost a weighted accept ranks by |
| `tinyrpc_server_accept_mode` | gauge | `mode` | `round_robin`, `shadow` or `weighted`: the rule the accept side currently applies |
| `tinyrpc_server_services` | gauge | none | Registered services |

### `GET /admin/config`

Returns the current snapshot and its version:

```json
{"version":3,"config":{"log.level":"\"info\"","rate_limiter.burst":"16"}}
```

### `POST /admin/config`

Body must be a JSON object. Every key is validated first; if any key is unknown,
read only or out of range the whole request is rejected and nothing is applied.
On success the snapshot is replaced, the version is bumped and the change
callback receives `(version, snapshot)`.

```bash
curl -s -X POST http://127.0.0.1:9100/admin/config \
  -d '{"log.level":"debug","rate_limiter.rate_per_second":500}'
```

Allowed keys and ranges:

| Key | Values |
| --- | --- |
| `log.level` | `trace`, `debug`, `info`, `warn`, `error`, `fatal`, `off` |
| `circuit_breaker.failure_threshold` | 1..1000 |
| `circuit_breaker.open_window_ms` | 1..600000 |
| `rate_limiter.rate_per_second` | 1..1000000 |
| `rate_limiter.burst` | 1..1000000 |
| `rate_limiter.identity_rate_per_second` | Greater than 0, at most `1.0e9` |
| `rate_limiter.identity_burst` | 1.0..`1.0e9` |
| `rate_limiter.identity_max_keys` | 1..65536 |
| `load_balancer.failure_threshold` | 1..1000 |
| `load_balancer.isolation_window_ms` | 1..600000 |

Read only keys (they need a restart): `server.listen_port`,
`server.max_frame_size`, `server.endpoint`, `rpc.frame_max_size`.

### `GET /ready`

Answers `200` with `ready`, or `503` with `draining` once the readiness callback returns
false or the plane has been asked to drain. This is the probe a load balancer reads; see
`POST /admin/drain` for the other way the answer turns negative.

### `GET /admin/status`

One answer to "what is this process", for an operator who does not want to correlate a
package version, a process table and three other endpoints:

```json
{"build":"0.9.0","uptime_seconds":41,"config_version":3,"draining":false,"ready":true,
 "requests_total":128,"errors_total":0,"connections":1,"active_requests":1,
 "audit_records":12,"audit_dropped":0,"log_level":"debug",
 "identities":[{"name":"oncall","role":"admin",
                "tokens":[{"id":"2026q4","not_before":0,"expires_at":1798761600}]}],
 "extra":{"rpc_inflight":"2","peer":"10.0.0.7"}}
```

| Field | Meaning |
| --- | --- |
| `build` | `tinyrpc::version()` of the header tree this binary was compiled against |
| `uptime_seconds` | Whole seconds since `start()` succeeded; `0` before that |
| `config_version` | The version `POST /admin/config` last bumped |
| `draining` | Set by `POST /admin/drain`, or by `AdminServer::drain()` |
| `ready` | The same verdict `GET /ready` answers with |
| `requests_total`, `errors_total`, `connections`, `active_requests` | The admin plane's own traffic, not the RPC server's |
| `audit_records`, `audit_dropped` | Omitted when no audit ring is attached: "nothing recorded" and "nothing attached" are different answers |
| `log_level` | The level this plane last accepted, omitted until one was set through it; the level the process started with is reported through `extra` |
| `identities` | Each identity's name, role, and the id and validity window of every token it holds; empty on a plane with no credential. Secrets are never rendered, here or anywhere else |
| `extra` | Whatever `AdminServer::set_status_source` returns, as strings |

The plane counts the status request itself, so `requests_total` is off by one in a
documented, always-positive direction.

### `POST /admin/drain`

Takes the instance out of rotation without closing the socket:

```bash
curl -s -X POST http://127.0.0.1:9100/admin/drain -d '{"grace_ms":5000}'
# {"draining":true,"grace_ms":5000,"already":false}
```

The body is optional; `grace_ms` defaults to `5000` and may be `0..300000`. The answer is
`202` and the plane stays up: `/ready` answers `503 draining` from then on, `/health` keeps
answering `200`, and `/admin/status` reports `"draining":true`. A second call answers
`{"already":true}` and runs nothing, so a retrying supervisor cannot stack shutdowns.

The plane does not stop itself, because deciding when the process dies belongs to whoever
wrote the `main`. `AdminServer::set_drain_handler` is the hook: it runs once, on the reactor
thread, with the requested grace.

```cpp
admin.set_drain_handler([&](std::chrono::milliseconds grace) {
    std::thread([&server, grace] {
        server.shutdown(grace);        // /admin/drain also tells the RPC server to drain
        reactor.stop();                // after that the owner may stop the loop
    }).detach();
});
```

Drain requests are audited like configuration changes, with scope `admin.drain` and
`grace_ms` in the detail, so `GET /admin/audit` answers "who took this instance out of the
rotation".

### `POST /admin/tls/reload`

Re-reads the TLS material without restarting, which is what `[tls] reload_interval` does on a
timer and what an operator wants the moment a secret manager has finished writing:

```bash
curl -s -X POST http://127.0.0.1:9100/admin/tls/reload
# 200 {"reloaded":true,"tls":true,"provider":"openssl"}
# 500 {"reloaded":false,"tls":true,"error":"INVALID_ARGUMENT"}
```

The body is ignored and there is nothing to send. `200` means the files opened and the engine was
swapped; `500` means they did not, and the engine that was already serving is still serving -- the
route is a diagnosis, not an outage. A plane with no material to read answers
`200 {"reloaded":false,"tls":false}` rather than claiming a file was opened.

What it re-reads is `AdminServerOptions::tls_reload`: a flag, a provider name to report, and the
verb that does the work. The usual target is the workload's assembly rather than the plane's own --
admin normally runs plaintext over the loopback, and the certificate that matters belongs to the
RPC listeners:

```cpp
auto assembly = tinyrpc::tls::make_assembly(document).value();   // the section the servers read
options.tls_reload.enabled  = assembly.enabled();
options.tls_reload.provider = assembly.settings().provider;
options.tls_reload.reload   = [assembly]() mutable { return assembly.reload_from_files(); };
```

A hook rather than the `Assembly` itself because `Assembly::reload_from_files()` needs a provider
symbol that a `TINYRPC_ENABLE_TLS=OFF` build does not carry: calling it from the plane's own header
would make a plaintext admin plane fail to link in exactly the build that has no TLS. The captured
copy is what makes the rotation visible -- an assembly is a handle onto state a reload swaps, so
every copy, including the one a server already holds, sees the new engine on its next handshake.
Left at its default the target is empty, and the route answers `"tls":false` without pretending.

A reload cannot change `enabled`, `provider` or `role`. Those describe a listener that is already
running, so the library refuses the attempt instead of rebuilding the socket underneath live
connections. Every attempt is audited with scope `admin.tls` and counted in
`tinyrpc_tls_reload_total{trigger="admin",result="ok"|"failed"|"off"}`.

## Status codes

| Code | When |
| --- | --- |
| 200 | Request served |
| 202 | Drain request accepted (`POST /admin/drain`) |
| 400 | Malformed request, invalid JSON, unknown key, out of range value or a `grace_ms` outside `0..300000` |
| 401 | Missing, malformed or unrecognised credential, or a token outside its validity window |
| 403 | `forbidden` (role below the route's requirement), `cross_origin`, or `missing_csrf_header` |
| 404 | No route for the path |
| 405 | Method other than `GET`/`POST` |
| 413 | Body above 64 KiB |
| 415 | A mutation sent with a form content type |
| 429 | Credential attempt refused by the throttle; carries `Retry-After` |
| 431 | Header block above 8 KiB or more than 64 headers |
| 500 | `POST /admin/tls/reload` could not load the material; the previous engine is still serving |

A refusal that a client is meant to fix carries a JSON body naming what to fix —
`{"error":"forbidden",...}`, `{"error":"unsupported_media_type","required":"application/json"}`,
`{"error":"missing_csrf_header","header":"x-tinyrpc-admin"}`,
`{"error":"too_many_requests"}` — so `curl -i` shows both the status and the reason.
