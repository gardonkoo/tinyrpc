# Discovery and reflection

Item 4 of [issue 40](https://github.com/gardonkoo/tinyrpc/issues/40) was the last place
where the framework had no seam: a call could only be aimed at an address literal the
caller already knew. The seam exists now — `net/resolver.hpp` and `net/async_resolver.hpp`
resolve names away from the reactor, `registry/registry.hpp` gives a client something to
subscribe to, and `rpc/reflection.hpp` publishes what a server offers. This document is
therefore read two ways: sections 2 to 9 are the plan that was followed, section 10
records where the tree deliberately departed from it, and section 11 is what is still
missing.

The order is forced by dependency, not by size. A registry hands out names, a name is
not an address, and only a resolved address can become a `BackendNode`. Reflection is
independent of both and could ship first, but it is the least urgent of the three, so
it goes last.

## 1. What the tree already gives us

Discovery sounds like a large feature until the existing pieces are counted:

| Already in place | Where |
| --- | --- |
| A client facade that owns balancer, breaker, limiter and pools | `rpc/rpc_client.hpp:85` |
| `add_node(name, host, port, weight)` as the single mutation point | `rpc/rpc_client.hpp:106` |
| A balancer strategy interface with `add_node` / `select` | `governance/load_balancer.hpp:93`, `:125` |
| One connection pool per node, found by node pointer | `rpc_client.hpp:371` |
| Per-node health, isolation window and probe | `governance/load_balancer.hpp` |
| An interceptor chain on both sides, already carrying identity | `rpc/interceptor.hpp` |
| An admin HTTP plane with fixed routes and per-identity roles | `http/admin_server.hpp` |
| A bounded INI parser and a restricted JSON parser | `config/` |

Two conclusions follow, and they are the whole design:

1. **Discovery is a client-side table refresh.** The balancer already accepts nodes one
   at a time and the pool already owns their connections; a registry only decides *when*
   `add_node` is called. No wire change, no server change.
2. **Reflection is an ordinary service.** A service is registered like any other, so a
   built-in one needs no new dispatch path. The plan assumed the server kept a method map
   for that service to read; section 10 records that it does not, and what replaced it.

The layer that used to be thin was the transport itself, and #165 closed it: the resolver
always returned both address families, and `net/socket.hpp` now parses both of them, so an
IPv6 answer is one the socket layer can dial. `RpcClient::add_node` registers every answer
the resolver returns, and `can_dial()` now means "this literal parses" rather than "this is
v4", so the rule did not need a second edit on the day the parser learned v6 -- it simply
stopped rejecting. A name that answers with both families therefore registers one node per
address, keyed `host/address`, and the pool dials both; see section 10 for the budget that
pays for it and section 11 for the one case that still lands on this filter.

## 2. The three decisions this document settles

These are the questions that, answered late, cost a rewrite.

### 2.1 Resolution happens off the reactor, at exactly two call sites

`getaddrinfo` blocks, and no reactor thread may block. Resolution is therefore allowed
only in `RpcClient::add_node` (the caller's thread, before the node exists) and in the
registry apply step of section 5 (the client's control thread). It is never reachable
from a reactor, a handler, or a link.

The consequence is stated rather than hidden: a `watch` delta that carries a hostname
costs one blocking resolve on the control thread. A registry that hands out addresses
instead of names costs nothing. Both are supported; the difference is documented in the
`Registry` contract, not papered over.

### 2.2 A removed node drains; it is never dropped

When a node disappears, calls already in flight must be allowed to finish. Dropping them
turns a routine deploy into a burst of failures that the retry policy then re-sends to
the same node, because the balancer has not yet forgotten it.

So removal is two steps, and both are observable:

1. The node is marked **draining**: `select()` stops returning it, while its pool stays
   alive for the calls already holding leases.
2. Once its live-lease count reaches zero, the pool is destroyed and the entry erased.
   Idle connections are closed at the same moment rather than returned to the idle
   deque, so a released connection cannot outlive its node.

The alternative — close everything immediately — is what `ConnectionPool` already does on
a failed node, and it is the right answer for a *broken* node, not for a *removed* one.
The two paths stay separate.

### 2.3 `watch` may not touch the reactor

A registry is an external thing with its own thread. Its callback therefore runs on that
thread, and the only thing it may do is append a delta to a bounded queue. The reactor
drains that queue and applies the deltas to the balancer.

This is not defensive style. Two tables answer the readers, and neither tolerates a
callback writing to it. `RpcClientCore` publishes the node-to-pool mapping as an
immutable table behind an atomic pointer (`publish_table_locked()`), rebuilt and
swapped whenever the set of nodes changes, so a call reads one consistent table and
keeps the pools it names alive. `governance::LoadBalancer` keeps its node table
mutable instead, guarded by one mutex, because every selection reads it alongside the
strategy's own cursor and discovery rewrites it from another thread. A callback that
edited either one directly would be a data race that TSan catches on the first run and
nobody can reproduce locally; going through the queue is what keeps the two sides
apart.

The queue is bounded, and a full queue is a dropped-delta error reported to the registry,
which will resend on its next snapshot. Losing a delta is recoverable; an unbounded queue
is not.

## 3. Resolver

`net/resolver.hpp`:

```text
Expected<EndpointSet, ErrorCode> resolve(std::string_view host, std::uint16_t port);
```

- **Endpoint set, not one address.** A hostname may resolve to several addresses; the
  caller receives all of them and may register each as a node. Silent "take the first"
  is how a service ends up pinned to one of three replicas.
- **IPv4 and IPv6.** `getaddrinfo` with `AF_UNSPEC`, then a filter for `SOCK_STREAM`.
  Answers of both families come back as text, and each one is dialable: the endpoint is
  text because the caller hands it to `make_socket_address`, which decides the family. A
  family this seam does not carry is skipped by `socket_address_from_native`, so the
  filter is the seam's verdict rather than a second list of families kept here.
- **Bounded cache.** `DNS_CACHE_MAX_ENTRIES` (256) with `DNS_CACHE_TTL_MS` (30s), keyed
  by host:port, storing the full set. Negative results are cached for
  `DNS_NEGATIVE_TTL_MS` (5s) — short, because a negative answer during a rolling deploy
  is usually a race, not a fact.
- **No blocking on a cache miss inside a reactor** — enforced by contract, documented at
  every call site, and asserted in tests by calling `resolve` only from the two places
  section 2.1 names.
- **Errors are explicit**: `CONFIG_PARSE_ERROR` for a malformed name, `NOT_FOUND` for an
  empty answer, `IO_ERROR` for a resolver failure. No fallback to a stale entry.

Constants go in `constants.hpp`, per `proj.rules` §3.7.

## 4. Registry seam

`registry/registry.hpp`:

```text
class Registry {
  virtual Expected<std::vector<BackendNodeSpec>> snapshot() const = 0;
  virtual Subscription watch(OnDelta) = 0;   // move-only handle, stops on destruction
};
```

`BackendNodeSpec` is `{name, host, port, weight}` — the same fields `add_node` takes, so
the seam adds no vocabulary.

Three implementations, and the line between them is deliberate:

| Implementation | Where | Why |
| --- | --- | --- |
| `StaticRegistry` | core | The INI list the framework already loads. Discovery for deployments that do not have one |
| `FileRegistry` | core | A JSON or INI file re-read on mtime change. Reuses the bounded parsers; poll interval is `REGISTRY_FILE_POLL_MS` (1000) |
| etcd / Consul | adapter, outside the core | `proj.rules` §2 forbids third-party runtime dependencies in the core library and §14 requires them to be build-option gated. An adapter is a separate target that includes the core, never the reverse |

A subscription is RAII: dropping the handle stops delivery and leaves the registry with
no dangling callback. The handle is what makes "the client was destroyed during a
deploy" a non-event.

## 5. Client integration

`RpcClient::set_registry(std::unique_ptr<Registry>)`, effective before the first call.
On construction it takes `snapshot()`, resolves and adds every node, then subscribes.

Applying a delta:

1. `added` → resolve (control thread), `add_node` for each address, `publish_table_locked`.
2. `removed` → mark draining, stop returning the node from `select()`, erase when the
   live-lease count reaches zero.
3. `changed` (weight/priority only) → update in place; a changed host is `removed` +
   `added`, not a mutation, because a pool is bound to an address.

What does not change: the breaker and limiter stay per node as they are today. A node
that a registry re-adds does not inherit the old node's breaker state, because it is a
different endpoint — if it is the same endpoint that was flapping, the registry is the
thing that has to say so.

## 6. Reflection service

Registered like any service, named `tinyrpc.reflection`, on by default:
`TINYRPC_ENABLE_REFLECTION` is an `ON` build option, and `-DTINYRPC_ENABLE_REFLECTION=OFF`
is the build that removes the handler entirely (section 10 records why it went from off
to on).

| Method | Answer |
| --- | --- |
| `ListServices` | service names, sorted, capped at `REFLECTION_MAX_SERVICES` (256) |
| `ListMethods(service)` | method names for one service, sorted |
| `Describe(service, method)` | idempotent flag, streaming shape (unary / server / client / bidi), accepted metadata tags, and the request/response type names the IDL recorded |

Bounded on purpose: `REFLECTION_MAX_METHODS` (1024) per service and
`REFLECTION_MAX_RESPONSE_BYTES` (64 KiB) per answer, with the truncation flagged in the
reply rather than silently trimmed. An introspection endpoint that can be made to
allocate without bound is a denial-of-service with extra steps.

Reflection answers with `UNIMPLEMENTED` when disabled, like any unregistered method, so a
client cannot distinguish "off" from "old server" — and does not need to.

## 7. Compatibility

No wire change, so there is no matrix to write: a server that predates this work answers
`UNIMPLEMENTED` to reflection, and a registry is invisible to the peer. The only
compatibility statement worth making is that `add_node` keeps its current semantics, so
existing hand-written clients are unaffected.

## 8. Delivery plan

One PR, two commits, so review can stop after the first:

| Commit | Scope | Rough size | Gates |
| --- | --- | --- | --- |
| 1 | `net/resolver.hpp` with cache and error mapping; `registry/registry.hpp` with `StaticRegistry` and `FileRegistry`; tests for resolution failure, cache expiry, negative caching, watch lifetime | ~800 lines | all existing |
| 2 | `RpcClient::set_registry`, draining on removal, delta apply on the reactor; reflection service; end-to-end tests | ~700 lines | + tsan (watch path), + fuzz (`fuzz_http` untouched, reflection payload covered by a new case) |

Acceptance:

- A node added and removed through `watch`: calls follow the survivor, and removal leaves
  no pooled connection behind (assert on the pool's live count, not on a timing window).
- A `FileRegistry` file rewritten with one node removed: the change applies within two
  poll intervals and in-flight calls to the removed node still complete.
- Reflection lists a registered service and refuses an unknown one; disabled it answers
  `UNIMPLEMENTED`.

## 9. Non-goals of this plan

- No server-side registration protocol. A server does not announce itself to anything;
  the registry is a client-side input. Anything else is a product decision, not a gap.
- No DNS SRV / TXT discovery, and no resolver-side load balancing policy. The balancer
  already makes that decision.
- No etcd or Consul client in the core library, and no build that silently requires one.
- No change to health checking. A node's isolation window and probe stay as they are;
  discovery decides membership, health decides reachability, and conflating them would
  make both harder to reason about.

## 10. As built

Three things the tree decided differently from the plan above, recorded here because a
plan that is silently contradicted by the code is worse than no plan.

- **Reflection does not read the server's handler table.** `rpc/rpc_server.hpp` registers
  one handler per *service*, not one per method, so there is no method map to enumerate.
  Descriptors are therefore published by the application into a `ReflectionCatalog`
  (`rpc/reflection.hpp`), and `make_reflection_handler()` turns the catalogue into an
  ordinary service handler. Nothing in the dispatch path changed; what changed is where
  the method names come from -- the application knows them, the server never did.
- **The switch is the absence of a handler, not a new error code.**
  `TINYRPC_ENABLE_REFLECTION` defaults to on and the test build pins it on regardless. Without
  it `make_reflection_handler()` returns a null handler, so the service is never registered
  and a caller sees the same `SERVICE_NOT_FOUND` it would see from a server that predates
  this work. The plan said `UNIMPLEMENTED`; the tree already has `NOT_SUPPORTED` for "this
  build cannot", and no new member was added to the public enum for a distinction a client
  cannot use.

  It went from off to on because the first question a new server is asked is what it can be
  called with, and a service that can only answer that after a rebuild is discovered by
  reading the caller's source instead. The handler is header only and registers one more
  service, so what a build keeps by having it is code nobody calls; `-DTINYRPC_ENABLE_REFLECTION=OFF`
  still removes it, and that is the build a minimal image should use.
- **Deltas are applied on the calling thread, at the start of `call()`.** The facade owns
  no thread of its own, so there is no control thread to drain the queue: `call()` applies
  a bounded batch (`REGISTRY_MAX_DELTAS_PER_APPLY`) before it selects a node, and
  `apply_registry_deltas()` is public for an application that would rather drive it from
  its own loop. Resolution still never runs on a reactor -- `call()` is a caller's thread.

- **Every answer the resolver returns is registered.** One name may answer with an A and
  an AAAA record, and both are endpoints a caller can reach, so both become nodes; a name
  with two answers of one family becomes two nodes as well, distinguished by the address
  suffix in the node name (`host/address`). `add_node` still asks `can_dial()`, but the
  predicate is now `make_socket_address()` rather than an IPv4 parser, so it rejects a
  malformed literal and not a family. The socket budget is the process-wide
  `ConnectionBudget`: each pool applies for its nodes against that budget, and a
  dual-stack name costs two nodes' worth of sockets because it is two nodes. It is not
  halved per node, because a budget that shrinks a node's share silently would cap a
  healthy replica at half the connections of a single-stack one.

  What this cannot fix is a name that answers AAAA while the peer listens on v4 only: the
  AAAA node is dialable, the dial fails, and `SOCKET_IO_ERROR` is not retryable, so that
  node stays out of service until the name changes. Choosing the family by racing the two
  dials (Happy Eyeballs) is the usual answer and is out of scope here; a name whose
  addresses are not interchangeable should be published as two entries.

The substantive decisions are unchanged: resolution at add and apply time only, removal as
a drain rather than a drop, and a watch callback whose only job is to fill a bounded queue.

## 11. What is still open

- **There is no server-side registry protocol.** The three sources in the tree —
  `StaticRegistry`, `FileRegistry` and `DnsRegistry` — all live in the client process:
  a table, a file the client watches, and a poll that expands a source's hostnames into
  replicas. A control plane that wants to push membership speaks a file or DNS today;
  an RPC registry service is not in the tree, and the admin plane's "registry" is the
  metrics registry, not service membership.
- **`DnsRegistry` has no SRV support.** It resolves A/AAAA records for the host and port
  the source entry already carries, so weights and ports come from the entry rather than
  from the name.
- **A dual-stack name has no family preference.** Both answers are nodes of equal weight,
  so a peer that listens on one family only is a name published wrong rather than a
  transport limitation; section 10 records the failed-node consequence and the two ways
  out. Happy Eyeballs is not implemented.
- **Reflection enumerates what the application published, not what the server registered.**
  `ReflectionCatalog` is filled by the application; a handler registered without a
  catalogue entry is invisible to a reflection client, and nothing cross-checks the two.
