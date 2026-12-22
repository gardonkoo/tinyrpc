# Admin plane hardening: rules for a deployment

This is the operational half of `docs/security.md`. That document says what the
plane enforces and where it stops short; this one says what an operator has to
arrange around it, and what each refusal is telling them. Every number named here
is a constant in `include/tinyrpc/constants.hpp`; every status and body is
documented in `docs/http_admin_api.md`.

## 1. Where the port may be reachable

The plane binds to a loopback address and answers every route there without
further configuration. Anything else needs two things at once —
`AdminServerOptions::allow_remote` and at least one identity — and `start()`
refuses the combination otherwise with `INVALID_ARGUMENT` rather than opening an
unauthenticated management port. That refusal is the design: "I turned on remote
by accident" is not a state the library will enter.

The plane does not terminate TLS itself. Three arrangements are supported, in
decreasing order of how much they rely on the network:

- **Loopback behind a local proxy.** The plane listens on `127.0.0.1:9100`; a
  reverse proxy on the same host terminates TLS and forwards to it. This is the
  arrangement the defaults assume.
- **Loopback, reached over an SSH tunnel or a service mesh sidecar.** The plane
  stays plaintext and local; the tunnel is the authenticated hop.
- **`allow_remote` with TLS at the proxy.** Only for a deployment that has to have
  the port on a routable interface. Then the proxy must forward `Host` and
  `Origin` unchanged (section 4 depends on both), must not strip
  `x-tinyrpc-admin`, and must be the only path to the port — a listener on
  `0.0.0.0` is reachable without the proxy by anyone who can route to it.

## 2. Credentials: what a token is now

A credential is a table of identities, each with a name, a role (`viewer` <
`operator` < `admin`) and a list of tokens. A token is
`AdminToken{id, secret, not_before, expires_at}`: the two instants are epoch
seconds and `0` means no bound on that side, and `id` is the label that appears in
the audit trail, in the log and on `GET /admin/status`.

A rotation is two publishes, not one:

1. `set_identities()` with the new token added next to the old one. Both work, so
   clients can be moved at their own pace.
2. `set_identities()` again, without the old one, once `GET /admin/status` shows
   nothing still authenticating with it.

`GET /admin/status` lists each identity's token ids and windows and never the
secrets, which is what makes "is the key I am about to drop still in use" and
"does this one expire before the rotation window ends" answerable from the plane
itself. A window is the way to make a rotation finite: set `expires_at` on the
token being retired and the deadline is enforced rather than remembered.

A token outside its window is answered `401`, exactly like a wrong secret, so a
caller cannot use the status code to learn that a secret it guessed is real. The
refusal is counted apart (`auth_expired_count()`) and audited with the identity and
the token id, and it is deliberately *not* charged to the attempt throttle: an
expired key is a rotation that went wrong, and throttling it would turn a
configuration mistake into a lockout.

## 3. Failed attempts and the `429` contract

A rejected credential is charged against two token buckets:

| Bucket | Rate | Burst | Purpose |
| --- | --- | --- | --- |
| Per source address | `ADMIN_AUTH_SOURCE_FAILURE_RATE_PER_SECOND` (0.5/s) | `ADMIN_AUTH_SOURCE_FAILURE_BURST` (5) | one host cannot guess fast |
| Plane wide | `ADMIN_AUTH_GLOBAL_FAILURE_RATE_PER_SECOND` (5/s) | `ADMIN_AUTH_GLOBAL_FAILURE_BURST` (20) | a botnet cannot guess fast either |

The table is bounded by `ADMIN_AUTH_MAX_SOURCES` (1024 keys, oldest first out), and
the key is the address the connection came from, captured once at accept and carried
on the request as `HttpRequest::peer`. No secret-derived bytes enter the table: a
bucket keyed by something the caller chooses is how a limiter becomes the leak it was
meant to prevent.

Two properties are worth stating because they are the whole reason the merge order
matters:

- **A correct credential is never refused by an armed bucket.** The charge happens
  after the comparison, not before it. A client that has the right token gets in
  however much guessing preceded it.
- **A spent budget answers `429`, not `401`.** `Retry-After: 1`
  (`ADMIN_AUTH_RETRY_AFTER_SECONDS`) and `{"error":"too_many_requests"}`. The two
  statuses mean different things to a client — wrong secret versus stop and wait —
  and a supervisor that retries a `401` in a loop is exactly the traffic the
  throttle exists to shed.

What to alert on:

| Counter | Meaning | A good alert |
| --- | --- | --- |
| `auth_failure_count()` | attempts rejected as wrong | any sustained rate, split by peer from the audit trail |
| `auth_throttled_count()` | attempts answered `429` | a source that stays throttled, or a spike across many sources (that is the plane-wide bucket) |
| `auth_expired_count()` | valid tokens outside their window | any, after a rotation — it means a client is still on the retired key |

The audit trail carries one line per refusal *episode*, not per attempt: the first
refusal of a burst is written (`scope=admin.auth`, caller `anonymous`, outcome
`UNAUTHENTICATED` or `RESOURCE_EXHAUSTED`), the rest are counted. That bound is not
politeness — the ring is finite, and a guesser able to flush it would erase the
record of what the operator did.

## 4. When a browser can reach the port

A page in a browser cannot do three things, and the plane refuses exactly those on
every mutation (`POST /admin/config`, `/admin/drain`, `/tls/reload`):

| What a page cannot do | What the plane answers |
| --- | --- |
| pick a content type outside the three form encodings | `415 unsupported_media_type`, `required: application/json` |
| forge an `Origin` that disagrees with the `Host` it reached | `403 cross_origin` |
| set a custom header without a preflight the plane never answers | `403 missing_csrf_header`, naming `x-tinyrpc-admin` |

The header is demanded only of a request that carries an `Origin`, because that is
the one marker a browser always sends on a mutation and a script almost never
sends. A `curl`, a supervisor or an ops script sends neither an `Origin` nor a form
content type and is unaffected.

The check is the last step of authorisation — authentication, then authority, then
shape — so an unauthenticated cross-site POST is still `401` and cannot be used to
probe what the plane would otherwise accept. There is **no configuration switch to
turn the guard off**. An exemption is how this kind of check rots, and the honest
escape hatch is fixing the client that is wrong: a browser dashboard calls the
plane from JavaScript with `x-tinyrpc-admin` set, from the origin it is served from.

Two proxy mistakes defeat the guard and are worth checking during a rollout: a proxy
that rewrites `Origin` (some do, to make backends "same host") and a proxy that
rewrites `Host` to the upstream address. Either turns rule two into a comparison of
two different facts.

## 5. The audit copy

Every administrative decision writes one record. `RingLog` keeps the last
`AUDIT_RING_CAPACITY` (4096) in memory for `GET /admin/audit`; `AsyncFileSink` is
the durable copy. Both take the same `audit::Record`, so they can be wired together
through `audit::fan_out`:

```cpp
tinyrpc::audit::RingLog ring;
tinyrpc::audit::AsyncFileSink file("/var/log/tinyrpc/admin.jsonl");
file.open();
admin.set_audit_sink(tinyrpc::audit::fan_out({
    [&ring](const tinyrpc::audit::Record& record) { ring.append(record); },
    file}));
```

`AsyncFileSink` is a sink by shape (`operator()`), which is what lets it sit beside
`RingLog` in one `fan_out` without the admin plane learning about threads. Recent
and durable are not an either-or decision.

The JSON line is stable and ordered:
`seq`, `service`, `method`, `caller`, `role`, `token_id`, `peer`,
`config_version`, `scope`, `detail`, `connection`, `request`, `outcome`. `method`
is the verb and path together, because two records that differ only by verb are the
one pair a reader will confuse. `token_id` is empty for a caller that presented an
untagged token; `peer` is the address the request arrived on, captured once when the
connection was accepted.

`Durability` is the trade, and it is worth choosing on purpose:

| Setting | One `fsync` per | Bounded loss on a crash |
| --- | --- | --- |
| `EveryRecord` (default is `SyncCritical`) | record | nothing accepted and acknowledged |
| `SyncCritical` | record whose outcome is not `OK` | the successful bulk since the last refusal; the lines an incident review actually reads are on disk |
| `OnRotation` | rotation (`AUDIT_FILE_MAX_BYTES`, 64 MiB) | one file's worth |
| `OnShutdown` | `close()` | everything since start |

The distinction the settings encode is `fflush` versus `fsync`: `fflush` hands the
bytes to the kernel, so they survive the *process* dying, and only `fsync` makes
them survive the *machine* dying. A process killed with `SIGKILL` loses nothing that
was counted as written; a box losing power can lose up to the batch that was not
synced. `close()` (and the destructor) drains the queue first and syncs after the
writer stops, which is what "flush on shutdown" means here.

The queue is bounded on purpose (`AUDIT_ASYNC_QUEUE_CAPACITY`, 4096 records,
batched at `AUDIT_ASYNC_BATCH_MAX`). A full queue is a counted drop
(`dropped()`), and the dropped record still consumes its sequence number — the gap
in the file is how a reader learns that something is missing, which is more honest
than a file that reads as complete. `submitted()`, `written()` and `dropped()` add
up. Nothing a sink returns can change an answer to a request: losing an audit line
must not take a caller down with it.

## 6. What is still not covered

Stated here so neither half of the story is mistaken for the other; the same items
appear with their design reasoning in `docs/security.md` §6.

- **No revocation list.** A leaked token works until the table is replaced or its
  window closes. There is no per-token kill switch and no "revoke everything issued
  before Tuesday".
- **No at-rest protection.** The tree has no SHA-256 and TLS is optional, so a
  secret is compared against the plaintext the configuration holds.
- **Attempt accounting is per source address, not per token.** Guessing spread over
  many addresses meets the plane-wide bucket rather than a per-secret budget, and a
  deployment behind one NAT presents one key for everyone behind it.
- **No TLS on this listener.** Terminate at a proxy, or keep it on loopback.
- **The drop counters are on the sink, not in a metrics registry.** Wire
  `AsyncFileSink::dropped()` into whatever publishes your gauges; a scrape will not
  see it by itself.
