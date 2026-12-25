# Authorization, audit and peer limits

Stage E of issue 40. Where D made a client able to learn about a server, this stage makes
the process readable and controllable while it runs: who may call what, what happened, how
loud a peer may be, and what a configuration change actually changes.

## 1. Baseline before this change

- `rpc/interceptor.hpp` had `make_auth_interceptor` (token to `caller.identity`),
  `make_audit_interceptor` with an `AuditSink` callback, `ConcurrencyLimiter` keyed by
  the method (now the `Package.Service/Method` form), and the server's interceptor
  chain. Nothing answered "may this caller
  run this method".
- The audit link existed but nothing durable consumed it: the only sink anyone wired was a
  test lambda.
- `TokenBucketRateLimiter` had one bucket and no keying; the server had a global connection
  cap and did not know its peers' addresses at all.
- `POST /admin/config` bumped a version and replaced a snapshot. Components built at
  startup kept the options they were constructed with -- a version number recording a
  change nothing adopted.

## 2. E1: authorisation by scope

`rpc/authorization.hpp` holds two tables and one link.

- `ScopePolicy` maps `service.method` to the scope it needs, with two wildcards:
  `service.*` for a whole service and `*` for everything. Precedence is exact, then service,
  then global, because the reason to write a service level rule is to make an exception to
  a global one and not to be overridden by it. A method with no rule is open; an empty
  scope removes a rule.
- `ScopeGrants` maps an identity to the scopes it holds, with `*` meaning administrator.
  Written as a grant rather than as a bypass inside the link, so one place decides and the
  audit line records the scope that was asked for either way.
- `make_authorization_interceptor` reads the identity the auth link resolved, refuses with
  `PERMISSION_DENIED` when it is missing or short, and writes the required scope into
  `caller.scope` so the audit link can name it.

A caller with no identity is refused rather than trusted: "may" cannot be answered without
"who", and a chain with this link but no auth link in front of it fails immediately instead
of quietly authorising everyone.

`PERMISSION_DENIED` is new on both sides: `ErrorCode::PERMISSION_DENIED = 108` and
`RpcStatus::PERMISSION_DENIED = 10`. A peer that predates the value decodes the frame and
answers `INTERNAL_ERROR`, which is the right shape: it cannot name the refusal but does not
mistake it for a success.

## 3. E2: audit that leaves the process

The record type moved to `audit/audit_log.hpp` (`audit::Record`), because the admin plane
writes the same records for configuration changes and must not include the RPC layer to do
it. `rpc::AuditRecord` and `rpc::AuditSink` remain as aliases, so nothing that used them
changed. Two fields are new: `scope` (from the authorisation link) and `detail` (free text,
bounded by `AUDIT_RECORD_MAX_TEXT`).

Two sinks ship:

- `RingLog`, a bounded ring that assigns sequences and pages by cursor. Bounded on purpose:
  an operator reads the tail, and an unbounded buffer is a memory leak with a nice name.
  What rolled out is counted, so a quiet service can be told apart from a busy one.
- `RotatingFile`, one JSON line per record, rotated by size, keeping the live file plus
  history. Every line is flushed: the record of a refused call is worth more than the
  syscall. A write failure is counted, never thrown -- losing an audit line must not take a
  caller down with it.

`fan_out` puts one record in both, which is the wiring an application wants: recent and
durable are not an either-or decision.

`GET /admin/audit?after=<seq>&limit=<n>` pages the ring. The route exists whether or not a
log is attached and says which it is (`404` with `audit log not attached`): an empty page
and a missing log are different answers.

Both halves have since grown, in the #118 hardening work:

- **The record names a principal.** `role`, `token_id` and `peer` joined the type, and
  `caller` is the identity a credential resolved to (`anonymous` for a refusal, never the
  plane, because that would read as if somebody had authenticated).
- **The durable copy can be asynchronous.** `AsyncFileSink` queues records on a bounded
  queue and writes them from one thread, a batch per `fwrite`, so the caller that just
  refused a call pays a push instead of a syscall. `Durability` is where the loss trade is
  made explicit: `EveryRecord`, `SyncCritical` (the default, and the reason `RotatingFile`
  flushing every line was never the same promise as surviving the machine), `OnRotation`
  and `OnShutdown`. A full queue is a counted drop that still consumes its sequence
  number, so the gap in the file is how a reader learns something is missing.
- `RotatingFile` itself still flushes every line and is unchanged otherwise; the shipping
  policy is a property of the sink in front of it.

The deployment rules that follow from this — exposure, rotation with windows, the `429`
contract, the CSRF guard and which durability to pick — are in
[`admin_hardening.md`](admin_hardening.md).

## 4. E3: per-peer and per-connection limits

- `peer_text()` reads the peer address at accept, before a TLS transport takes the
  descriptor, and `Connection` carries it. The server copies it onto `CallContext::peer`;
  `getpeername()` per call would be a syscall on the hot path. Since both families are
  reachable, that text is dotted for a v4 peer and compressed colon form for a v6 one
  (`::1`), and nothing downstream parses it except `peer_key()` -- a peer identity is
  reported as it arrived, because it is the caller's, not this tree's.
- `peer_key()` aggregates: IPv4 to `/24`, IPv6 to `/64`, both derived from the address
  bytes rather than the text, so a compressed literal is reduced like any other and
  `::ffff:a.b.c.d` counts as the IPv4 peer it is. Anything it cannot parse (a unix peer, a
  hostname, garbage) is keyed as written -- merging unrelated peers into one bucket is worse
  than a fine key. Empty stays empty and is not charged.
- `PeerRateLimiter` holds one token bucket per aggregated key, bounded by
  `PEER_LIMIT_MAX_KEYS`, evicting the least recently used when full: a map keyed by
  something the peer chooses is how a limiter becomes the leak it was meant to prevent. A
  peer that comes back is charged as new, which errs towards letting it in.
- The per-connection cap is a separate in-flight count, because it answers a different
  question: the bucket asks "is this block sending too much", the cap asks "is this socket
  holding too many unanswered calls". Connection id 0 is not charged -- there is no window
  to charge.
- `make_peer_limit_interceptor` answers `RESOURCE_EXHAUSTED` for both refusals, and gives
  the connection slot back however the chain exits.

## 5. E4: configuration that is adopted

- `CircuitBreaker` and `TokenBucketRateLimiter` grew live knobs: the threshold, the open
  window, the rate and the burst are atomics read on the path that uses them. A threshold
  already passed by the current failure count does not open the breaker on the change
  itself; the next failure judges by the new value, so every transition stays in
  `on_failure()`. A window already open keeps the duration it was decided with. A bucket
  keeps its tokens: a limit change is a limit change, not a fresh burst for everyone.
- `ConfigApplier` owns `key -> adopter` and applies a whole snapshot in one pass, on the
  caller's thread, so the admin request answers knowing the components are current. A key
  nothing adopts is reported, not ignored, because a silent no-op is exactly the failure
  this class exists to end.
- `AdminServer::set_config_applier` wires it, and the response now carries `adopted` and
  `unadopted`. Every successful change writes one audit record with `before` and `after`
  for exactly the keys the request touched -- the difference between an audit line that lets
  an operator undo a mistake and one that only says a mistake happened.

## 6. What was deliberately not done

- No policy language: a key to a scope, not a rule engine. A table an operator can read in
  one screen beats an expression syntax nobody can check.
- No distributed rate limiting: the bucket is per process, like every other governor in the
  tree. A cluster-wide limit needs a shared counter, which is a dependency the core does not
  take.
- No authentication changes: tokens, credentials and `caller.identity` are as they were.
  This stage decides what an identity may do, not how it proves itself.
- No admin UI: `/admin/audit` answers JSON and stops there.

## 7. Delivery

One PR, two commits (implementation, then tests and this document), squashed on merge.
Gates unchanged: the existing gates. Acceptance, as written in issue 40: a call without
the right scope is refused and audited, an over-limit peer address is shed, and a breaker
built before the config change answers with the new threshold after it.
