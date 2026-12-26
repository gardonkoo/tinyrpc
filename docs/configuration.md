# Configuration

What can be tuned at runtime and how each knob behaves: static INI and
dynamic JSON parsing, load balancing strategies, circuit breaking, rate
limiting, interceptors, retries and deduplication, and tracing export. Key
names, defaults and accepted ranges are tabulated in
[config_spec.md](config_spec.md); this page explains behaviour.

## Configuration

```cpp
#include <tinyrpc/tinyrpc.hpp>

auto document = tinyrpc::config::IniDocument::load_file("examples/server.ini");
if (!document) {
    // document.error() is CONFIG_PARSE_ERROR / LIMIT_EXCEEDED / ...
}
const auto port = document->get_int("server", "port");   // Expected<int, ErrorCode>
const auto level = document->get_or("log", "level", "info");
```

The parser handles `[section]`, `key = value`, `;` and `#` comments, blank
lines, CRLF input and duplicate keys (the later value wins). Parsing is bounded
by file size, line length, section count and keys per section; violations fail
with `LIMIT_EXCEEDED` before allocation runs away. Typed accessors report
`CONFIG_KEY_NOT_FOUND` for missing entries and `CONFIG_PARSE_ERROR` or
`CONFIG_VALUE_OUT_OF_RANGE` for bad numbers. `examples/server.ini` is a complete
sample covering the server, thread pool and log settings.

### Dynamic JSON

```cpp
#include <tinyrpc/tinyrpc.hpp>

auto document = tinyrpc::config::JsonParser::parse(payload);
if (!document) {
    // CONFIG_PARSE_ERROR / LIMIT_EXCEEDED / CONFIG_VALUE_OUT_OF_RANGE
}
const auto* level = document->find("log_level");       // nullptr when absent
const auto text = level->as_string();                   // Expected<string_view>
```

The JSON parser is a hand-written recursive descent parser for the admin
configuration subset: null, bool, integer and double numbers, strings with the
full escape set (including `\uXXXX` and surrogate pairs), arrays and objects. It
enforces a document size cap, recursion depth, string length, array element and
object member limits, rejects trailing bytes, comments, trailing commas and
non-standard numbers, and reports accessor type errors as
`CONFIG_TYPE_MISMATCH`. Numbers that do not fit `int64` are kept as doubles so
`as_int()` reports `CONFIG_VALUE_OUT_OF_RANGE` instead of failing the document.

## Address families

Every place that takes a host takes both families, and a literal is spelled the same way
on the server and the client side: `::1` is the address, `[::1]` is the same address when
it has to sit next to a port (`[::1]:9000` in an endpoint, `[::1]` in a `Host` header or a
`:authority`). The parse, the port, the family, and the sockaddr the syscall wants are all
derived in `net/socket.hpp`; nothing above it asks which family it is holding.

**A listener serves one family.** `IPV6_V6ONLY` is set to `SERVE_ONE_FAMILY` (1) on every
v6 listener rather than inherited from the host's sysctl, so the family a server reports,
the peer text it logs and the port it prints all describe one socket. Dual stack is
therefore two listeners:

```cpp
server.start("0.0.0.0", 9000);   // v4 callers
server.start("::", 9000);        // v6 callers
```

There is no `listen_dual()` convenience, on purpose: whether a process wants a second
listener on a second family is a deployment decision, and a helper that always opened one
would also open one where the host has no v6 route. A v4-mapped peer that arrives on the
v6 listener (`::ffff:a.b.c.d`) is still reported and aggregated as the v4 address it is.

**What is refused.** A zone id (`fe80::1%eth0`) is `INVALID_ARGUMENT`: a scope is a
property of a link, and accepting the text without applying `sin6_scope_id` would dial the
wrong interface. A malformed literal is refused the same way, which is what `can_dial()`
asks.

**What it costs.** A client whose name answers with both families registers one node per
answer, so that name holds two sockets where a single-stack one holds one. The socket
budget is the process-wide `ConnectionBudget`, applied per node, not halved: see
[discovery_and_reflection.md](discovery_and_reflection.md) §10.

**Where the io lives.** A transport, or anything else that carries bytes, asks
`tinyrpc/net/socket.hpp` instead of naming a platform call: `recv_socket()`, `send_socket()`,
`send_scatter_socket()`, `accept_socket()` and `send_fin_before_close()` are the five verbs, and
each one spells its own ABI. `scripts/check_socket_family.sh` fails the build when `recv`, `send`,
`accept`, `sendmsg` or `WSASend` appears outside that header, the backends under `net/internal/`
and the tests, because a second copy of one of them is a second place where "how does this ABI
move a byte" has to be right on its own.

The exhaustive list of knobs stays in [config_spec.md](config_spec.md); nothing here adds
a key, because "which family" is an address rather than a setting.

## Load balancing

```cpp
#include <tinyrpc/tinyrpc.hpp>

tinyrpc::governance::RoundRobinLoadBalancer balancer;
balancer.add_node({"node-a", "10.0.0.1", 9000, 2});   // name, host, port, weight
balancer.add_node({"node-b", "10.0.0.2", 9000, 1});

auto node = balancer.select(now_ms);                 // Expected<BackendNode*>
if (!node) {
    // NO_AVAILABLE_BACKEND
}
balancer.report_failure(**node, now_ms);             // isolates after the threshold
```

`BackendNode` tracks consecutive failures and an isolation deadline. Once the
failure threshold is reached the node is skipped by every strategy; when the
isolation window elapses it becomes selectable again and that attempt acts as
the probe, restoring it on success or isolating it again on failure. Five
strategies are provided: `RoundRobinLoadBalancer`, `RandomLoadBalancer` (seed
injectable), `WeightedRoundRobinLoadBalancer` (smooth weighted round robin),
`P2CLoadBalancer` and `ConsistentHashLoadBalancer`. The node count is capped by
`CLIENT_MAX_BACKEND_NODE_COUNT`.

### Power of two choices over measured latency

A node also carries what the client measured on it: an exponentially weighted
average of the call latency, and a gauge of calls that were handed to it and
have not reported back yet. `P2CLoadBalancer` draws two distinct nodes and takes
the better one, where better means the lower `ewma_latency_us * (inflight + 1)`:

```cpp
tinyrpc::governance::P2CLoadBalancer balancer;   // seed injectable, like Random
auto node = balancer.select(now_ms);             // counts one attempt on the node
const auto started = std::chrono::steady_clock::now();
auto outcome = call(**node);
const auto spent = std::chrono::duration_cast<std::chrono::microseconds>(
                       std::chrono::steady_clock::now() - started);
balancer.report_latency(**node, static_cast<std::uint64_t>(spent.count()));
if (outcome) {
    balancer.report_success(**node);             // closes the attempt
} else {
    balancer.report_failure(**node, now_ms);     // closes it and counts the failure
}
```

Two choices instead of one best node is what stops a stampede: a node nobody has
measured yet looks fast, and a strategy that always picked the minimum would send
every client there at once. Reporting the pair `select` / `report_*` is what keeps
`inflight` honest; a call that never reports has its attempt written off after
`CLIENT_ATTEMPT_IDLE_RESET_MS`, so a lost report cannot make a healthy node look
permanently busy. The average decays by `CLIENT_LATENCY_EWMA_DECAY_PERCENT` per
sample and one sample is clamped to `CLIENT_MAX_LATENCY_SAMPLE_US`, which keeps a
single hung call from defining a node.

### Consistent hashing and zones

`ConsistentHashLoadBalancer` places a call by a routing key instead of by turn.
The key is scored against every candidate (rendezvous, highest random weight) and
the highest score wins, weighted by the node weight:

```cpp
tinyrpc::governance::ConsistentHashLoadBalancer balancer;
balancer.add_node({"cache-a", "10.0.0.1", 9000, 1, "eu-west"});  // name, host, port, weight, zone
balancer.add_node({"cache-b", "10.0.0.2", 9000, 3, "us-east"});

auto node = balancer.select(now_ms, "tenant-42");   // the same key keeps the same node
```

A node that leaves moves only the keys it owned, which is what keeps a cache
behind the call path from going cold on a deploy; a heavier node takes a
proportional share of the keys. No ring is built and no virtual-node count is
configured, so there is nothing to tune when the pool grows. A call that carries
no key is spread round robin, because placing the empty key would be a preference
nobody expressed. The other strategies accept a key and ignore it, so a caller can
pass one without knowing which strategy is installed.

Every strategy also understands zones. `ZonePolicy` prefers nodes that declared
the client's zone; when that zone has no healthy node the default is to fall back
to another one, because a zone that isolates itself fails harder than a call that
crosses a boundary. `strict = true` returns `NO_AVAILABLE_BACKEND` instead, and a
node that declared no zone is never treated as local.

```cpp
tinyrpc::governance::ZonePolicy zone;
zone.local_zone = "eu-west";
balancer.set_zone_policy(zone);
```

### What the numbers are worth

`scripts/bench_gate.py` runs both benchmark binaries with JSON output and three repetitions,
keeps the median, and divides it by an anchor measured in the same run: the geometric mean of
the codec benchmarks, whose work does not depend on when the peer thread got a core. The ratio,
not the time, is what `bench/baseline.json` records and what the gate compares, because two
runs of the same commit on the same runner differ by up to twofold in absolute terms while the
ratio stays put. A ratio more than a quarter worse than the recorded one fails the job; the
benchmarks that round trip through a peer keep a wider band, because the anchor cancels the
host but not the luck of the scheduler. A benchmark with no entry is printed without being
judged, which is how a new one is added in the same change that measures it.

```bash
scripts/bench_gate.py run --tree build/gcc/bench --report bench-report.json
scripts/bench_gate.py check --report bench-report.json
scripts/bench_gate.py record --report bench-report.json   # after a deliberate change
```

`scripts/soak.sh` repeats the suite for a given number of minutes and samples the resident set
and the open descriptor count while it runs, because a descriptor kept per connection or a
buffer never released is invisible in one pass. A pass is never cut in half: the script stops
starting passes once the remaining budget cannot hold another one, so the run ends inside the
minutes it was given and the growth table is always printed, even when a signal ends the run
early. It runs nightly rather than per change; the job prints the growth table and keeps every
sample as an artifact.

### Service discovery

`include/tinyrpc/registry/registry.hpp` feeds the balancer from a source of
truth instead of a hand written node list. `FileRegistry` reloads a JSON table
when its mtime moves; `DnsRegistry` expands a name into its addresses and
follows the answers as they change.

```cpp
#include <tinyrpc/tinyrpc.hpp>

auto source = tinyrpc::registry::FileRegistry::open("backend.json").value();
auto discovery = tinyrpc::registry::DnsRegistry::open(source).value();

auto subscription = discovery->watch([&balancer](const tinyrpc::registry::RegistryDelta& delta) {
    for (const auto& spec : delta.added) {
        (void)balancer.add_node({spec.name, spec.host, spec.port, spec.weight, spec.zone});
    }
    for (const auto& name : delta.removed) {
        for (std::size_t i = 0; i < balancer.node_count(); ++i) {
            if (balancer.node_at(i)->name() == name) {
                balancer.retire(balancer.node_at(i));
                break;
            }
        }
    }
    // `changed` is weight and zone; a moved host arrives as removed + added.
});
```

`watch()` returns `Expected<Subscription>`; the handle is RAII and dropping it
stops delivery, so a discovery that outlives its client delivers nothing
rather than a dangling callback.

A row may declare the zone it runs in, in either shape:

```
{"nodes": [{"name": "alpha", "host": "svc-a", "port": 9000, "weight": 1, "zone": "eu-west"}]}

[node.alpha]
host = svc-a
port = 9000
zone = eu-west
```

That is what makes the zone preference usable with discovery: the client says which zone it
runs in, the table says where each replica runs, and nothing has to keep two lists in step. A
row without a zone declares none, and an undeclared zone is never the client's own. A zone that
moves while the client runs arrives as a `changed` entry and is applied to the node in place,
because the endpoint is the same and its pool is still good.

Every candidate address gets its own node named `name#0..#n` (a single
address keeps the plain name), weights are inherited from the source record
and the expansion is capped by `REGISTRY_MAX_NODES`. A name that resolves to
nothing is skipped and counted in `unresolved_name_count()` instead of
failing the whole table.

#### A poll that does not wait on the resolver

The watch thread re-resolves every `REGISTRY_DNS_POLL_MS` (5 s, chosen to sit inside a
typical resolver cache TTL) and emits a delta only when the table actually moved. It never
calls `getaddrinfo` itself: a refresh hands each name to `tinyrpc::AsyncResolver`
(`include/tinyrpc/net/async_resolver.hpp`), which runs lookups on `DNS_RESOLVER_WORKERS`
threads with at most `DNS_RESOLVER_QUEUE_MAX` requests outstanding, and the answers are
folded in on a later tick. One name whose name server has gone quiet therefore costs a worker
thread, not the deltas of every other name for the length of a resolver timeout.

Two rules follow from that, and both are visible from a delta:

* A name that has not answered yet keeps the address it last gave. Its nodes leave the table
  only after `REGISTRY_DNS_MAX_MISSED_POLLS` consecutive failures (3), because a blip in the
  resolver is not a decision about the deployment, and withdrawing then re-adding every
  replica of a service makes clients drop their pools mid-deploy.
* `snapshot()` answers the table as of the last poll -- the same view subscribers have, so
  the two cannot disagree. `open()` is the only step that blocks, and it is where a source
  that cannot be read fails.

`Resolver::resolve` refuses a thread that has declared it must not block (the
`BlockingForbiddenScope` a reactor holds while it dispatches) with `WOULD_BLOCK` rather than
parking an event loop, so the mistake is a lookup that fails with a name on it instead of a
loop that stops serving.

## Circuit breaking and rate limiting

```cpp
#include <tinyrpc/tinyrpc.hpp>

tinyrpc::governance::CircuitBreaker breaker({5, 5000});
if (!breaker.allow(now_ms)) {
    // fail fast, the backend is unavailable
}

tinyrpc::governance::TokenBucketRateLimiter limiter(1000.0, 2000.0);
if (!limiter.try_acquire(now_ms)) {
    // RESOURCE_EXHAUSTED
}
```

The breaker is a closed / open / half-open machine with a single half-open
probe: the threshold opens it, the window elapses into half-open, and the probe
either closes it or reopens it. `allow()` is safe from IO and worker threads and
uses compare-exchange transitions; rejection, open and close counters are
exposed for metrics. The rate limiter is a token bucket that starts full,
refills at `rate_per_second` from the caller's millisecond clock, clamps at the
burst capacity, accepts fractional costs and reports rejected acquisitions.

### A quota per caller identity

The peer limiter sheds a network; it cannot tell two tenants behind one load
balancer apart. `IdentityRateLimiter` adds a bucket per caller identity, and
`make_identity_limit_interceptor` charges the call to the identity the auth link
resolved:

```cpp
#include <tinyrpc/tinyrpc.hpp>

auto quota = std::make_shared<tinyrpc::governance::IdentityRateLimiter>();
options.interceptors.add(tinyrpc::rpc::make_audit_interceptor(sink));
options.interceptors.add(tinyrpc::rpc::make_auth_interceptor(std::move(auth)));
options.interceptors.add(tinyrpc::rpc::make_identity_limit_interceptor(quota));
options.interceptors.add(tinyrpc::rpc::make_limit_interceptor(limiter));
```

It sits after auth (an identity only exists once something resolved one) and
before the per-method capacity link, so one tenant is refused before it can take
the capacity another tenant needed. A refused call maps to `RESOURCE_EXHAUSTED`.
A call with no identity is charged to its aggregated peer key instead of being
let through: a deployment without auth must not gain a second, unlimited path.
The table is bounded by `IDENTITY_LIMIT_MAX_KEYS` (4096) and evicts the least
recently used bucket when full, because the key comes from the caller. Rates
default to `IDENTITY_LIMIT_RATE_PER_SECOND` (100/s) and
`IDENTITY_LIMIT_BURST` (200). The three knobs are hot reloadable as
`rate_limiter.identity_rate_per_second`, `rate_limiter.identity_burst` and
`rate_limiter.identity_max_keys`; `publish_metrics` reports
`tinyrpc_rpc_identity_shed_total` without labels, since an identity is user data
and does not belong in a series name.

### A share per caller socket

The two limiters above answer per call, and a call only exists once a frame has
been parsed. `governance::EdgePolicy` answers the questions that come before
that, at the accept and read points every protocol shares:

```cpp
#include <tinyrpc/tinyrpc.hpp>

tinyrpc::governance::EdgePolicyOptions edge;
edge.max_connections_per_peer = 8;
edge.requests_per_second = 200.0;
edge.request_burst = 400.0;

auto policy = std::make_shared<tinyrpc::governance::EdgePolicy>(edge);
options.edge_policy = policy;  // every HTTP listener takes the same object
```

It answers three questions:

- **How many sockets one caller holds.** `max_connections_per_peer` counts
  connections per aggregated peer — a /24 or a /64, the key `peer_key` builds —
  and a socket over the share is refused at accept, before a transport exists
  for it. The peer reads EOF rather than an answer, which is the one refusal
  that cannot be stated in the protocol being refused.
- **How fast one connection asks.** `requests_per_second` and `request_burst`
  bound the requests one connection may start. The one over the line is
  answered `RESOURCE_EXHAUSTED` — the status this protocol says when a budget is
  spent, the same one every other count-based refusal sends — and the connection
  stays up: arriving while the caller's own earlier requests are still running
  is not a fault in its framing, and closing the socket would take the pipelined
  work on it down with the one request that was over.
- **Whether a connection that started a frame is still sending it.**
  `min_read_rate_bytes_per_second` over `read_progress_grace_ms` is the average
  a connection must keep after its first byte. One that falls behind is closed
  the way an unfinished frame already is: no answer mid-frame, and the frame it
  was in the middle of is never handed on. `0` disables the budget, which is
  the default because a peer on a slow link may still be worth serving.

The window restarts only when a transfer really begins — nothing buffered and
nothing outstanding — so a peer trickling one large frame cannot reset its own
budget by reading slowly.

The table is bounded by `max_keys` and evicts the coldest peer in constant
time. A peer that still holds an open socket is pinned out of reach, because
forgetting its open count would let a caller over its share buy itself back by
making the table wrap around; the table therefore sits above `max_keys` while
every peer in it is connected, which is the price of not losing a count.

`set_enabled(false)` stops the refusals without dropping the connections
already counted, and `rejected_connections()`, `rejected_requests()` and
`slow_clients_closed()` report what each of the three answers turned away.

One policy object serves every accept point — HTTP/1, HTTP/2, the mux and the
native listener — so a deployment installs one and gets one answer. On the
native side it reaches the connection manager through
`RpcServer::Options::edge_policy`; setting `connections.admission_factory` by
hand as well is refused at construction with `ALREADY_EXISTS`, since two
factories would answer the same question with two unrelated verdicts. The
charge a socket takes lives in its connection and is returned when that
connection ends, on every path, including the ones that never finish a
handshake.

The policy bounds sockets and bytes; it does not decide which calls run. The
peer, identity and method limiters above do that, and a deployment usually
wants the edge policy in front of them: a socket refused at accept costs no
parse, no bucket and no log line.

### A capacity quota per method

The identity quota sheds a caller; it says nothing about how much of the worker
pool one method may take. `ConcurrencyLimiter` bounds that: how many calls one
service method may hold in flight at once, with a bound per method and a default
for everything the table does not name.

```cpp
#include <tinyrpc/tinyrpc.hpp>

tinyrpc::rpc::ConcurrencyLimitOptions quota;
quota.default_limit = 64;
quota.limits.emplace(tinyrpc::rpc::method_quota_key("Search", "Query"), 8);
quota.limits.emplace(tinyrpc::rpc::method_quota_key("Search", "Suggest"), 0);

options.use_method_quota = true;
options.method_quota = std::move(quota);
```

The key is `Package.Service/Method` — the slash form `method_quota_key` builds,
and the string the metrics carry. Setting `use_method_quota` makes `start()` build
the limiter and register it under the `governance.method_quota` slot;
`RpcServer::method_quota_limiter()` returns it, so a caller reads a bound with
`limit_for()`, moves one with `set_limit()` or the default with
`set_default_limit()` on a running server, and `retry_hint_ms()` reports the
suggested wait. Hand-wiring `make_limit_interceptor` into `Options::interceptors`
while the switch is on is refused at `start()` with `ALREADY_EXISTS` naming the
slot. The default bound is `METHOD_QUOTA_DEFAULT_LIMIT` (64 calls); `0` is not
"unlimited" but "closed", which is how one method is taken out of service without
a rebuild.

A refused call is answered `RESOURCE_EXHAUSTED`, on the server and on the wire:
one capacity fact, one status, so a client reads a spent method quota the same
way it reads a spent peer bucket, and a client that already retries a shed peer
retries this without a change -- `make_retry_interceptor` repeats it. The refusal
leaves one DEBUG line naming the method, its bound, the calls in flight and the
suggested wait (`METHOD_QUOTA_RETRY_HINT_MS`, 100 ms by default), and the same
number travels on the answer: the reply's metadata block carries `RETRY_HINT_MS`
(see [codec_spec.md](codec_spec.md)), so the caller reads the wait where it
decides about a repeat instead of from a log it may not have. `RpcClient` treats
it as a floor under its own backoff -- the schedule `options.retry` was configured
with still applies, and the longer of the two is what it waits. A caller that does
not retry sees nothing new: an answer with no capacity refusal behind it carries
no such entry at all.

The quota bounds how much of the shared worker pool one method occupies; it does
not reserve a worker for anyone. A deployment that relies on it to keep a second
method answerable sets its overrides so their sum stays below `worker_count`, or
gives that method a pool of its own through `service_workers`: a blocking handler
in a method whose bound exceeds the pool still starves the others, because nothing
preempts a handler.

`publish_metrics` reports both halves:
`tinyrpc_rpc_method_quota_shed_total{method="Package.Service/Method"}` counts the
calls the quota turned away, and
`tinyrpc_rpc_governance_builtin_wired{link="governance.method_quota"}` is 1 when
the server built the link itself. The method name is not user data — it is written
in the IDL — so unlike an identity it stays a label.

## Interceptors, retries and deduplication

```cpp
#include <tinyrpc/tinyrpc.hpp>

// Server: auth, audit and per-method capacity as links around every routed call.
tinyrpc::rpc::AuthOptions auth;
auth.credentials.push_back({"token-for-svc-a", "svc-a"});
options.interceptors.add(tinyrpc::rpc::make_audit_interceptor(sink));
options.interceptors.add(tinyrpc::rpc::make_auth_interceptor(std::move(auth)));
options.interceptors.add(tinyrpc::rpc::make_limit_interceptor(limiter));

// Client: attach a credential, then let the retry link repeat a safe call.
channel.set_interceptors(std::move(links));
```

A link is `Expected<Buffer>(CallContext&, const Next&)`: it may answer instead of calling
`next`, it may edit a copy of the metadata block before handing over, and it may inspect
the outcome afterwards. Links run in the order they were added, so the first one added is
outermost; the handler never sees the chain's copy of the metadata, which is what keeps a
credential out of a service that would log it.

`make_retry_interceptor` repeats only `OVERLOADED`, `RESOURCE_EXHAUSTED`,
`CONNECTION_CLOSED` and `CONNECTION_TIMEOUT`, only up to `RetryPolicy::max_attempts`, and
only for a call that
carries an idempotency key or was marked repeatable with `make_idempotent_marker()`.
The backoff is full jitter over `50 ms x 2^n` capped at 500 ms, and both the jitter and the
sleep are injectable through `RetryHooks` so a test asserts the schedule instead of
waiting it out.

#### Waiting without parking a thread

Two rules keep the link from turning a backoff into a stall. `RetryPolicy::wait =
WaitMode::none` makes it repeat without waiting at all, for a link whose thread is shared
with work that is not this call's. And the backoff may not be spent out of the caller's
own budget: `FrameMetadata::deadline_unix_ms` is compared with the clock before every
wait, and a pause that does not fit in the time left is not taken — the call answers with
the error it already has instead of arriving late.

The second rule also applies without being asked when the thread has promised not to
park. `EpollReactor` marks its thread with `BlockingForbiddenScope` while it dispatches
events and posted tasks, and a retry link that finds itself there repeats immediately
rather than sleeping: a handler that makes an outbound call has no business stopping the
loop that is serving everyone else. `tinyrpc/util/internal/blocking.hpp` exposes the same mark for
a caller that wants to make that promise on its own threads.

### A retry budget

`max_attempts` bounds one call, not the client: a hundred calls failing at once still
multiply the load a struggling backend sees by three. `RetryBudget` is the bound on that
amplification, a token bucket shared by every retry link of one client — a retry spends a
token, a call that returns earns a fraction of one, and retries stop once the balance
reaches the reserve:

```cpp
auto budget = std::make_shared<tinyrpc::rpc::RetryBudget>();
// A retry costs one token; a success earns 10% of one; the last half of the
// bucket is a reserve retries may not spend. All three are RetryBudgetPolicy.
channel.add_link(tinyrpc::rpc::make_retry_interceptor(policy, hooks, budget));

budget->available_tokens();   // what is left, in whole tokens
budget->reset();              // back to the ceiling
```

Without a budget the policy is the only bound, which is what a single channel wants; with
one, a client whose calls succeed keeps its ability to retry and a client failing
everywhere loses it, which is the direction that matters — the failing client is the one
whose retries do harm.

`make_idempotency_interceptor` replays the first successful answer for a repeated
`(service, method, key)` within `IdempotencyStore::Options::ttl`, keeping at most
`capacity` entries with least-recently-used eviction. Failures are never remembered.
The dedup is bounded by the TTL and by the process: it removes the common duplicate, a
retry whose answer was lost, and does not claim exactly-once execution.

## Tracing

`include/tinyrpc/trace/` carries one hop of a call as a span: the ids that tie it
to the rest of the trace, what was called, how long it took and how it ended.
Nothing is traced until an exporter is attached, and the `[trace]` section of the
startup INI is the switch:

```ini
[trace]
enabled = true
endpoint = 127.0.0.1:4318        ; OTLP/HTTP collector
service_name = checkout-api
sample_ratio = 0.1               ; keep a tenth of the traces
```

```cpp
#include <tinyrpc/tinyrpc.hpp>

auto document = tinyrpc::config::IniDocument::load_file("examples/server.ini");
auto options = tinyrpc::trace::parse_trace_options(document.value());
auto pipeline = tinyrpc::trace::make_trace_pipeline(std::move(options.value()));
if (!pipeline) {
    // CONFIG_*: the section cannot be honoured, and says which value is wrong
}
tinyrpc::rpc::RpcServer::Options server_options;
server_options.sampler = pipeline.value().sampler();
server_options.exporter = pipeline.value().exporter();
```

Both accessors are null while `enabled` is false, which is what keeps an
untraced deployment at its old cost: the server, the channel and the client
facade each test the exporter once per request, and with none set no span is
started and no id is minted for one.

Exports are batched onto their own thread, so a reactor never waits for a
collector:

```cpp
pipeline.value().flush();                 // on shutdown: deliver what was accepted
pipeline.value().exported_span_count();   // spans the sink took
pipeline.value().dropped_span_count();    // spans the queue could not hold
```

A queue that fills up drops spans and counts them, because losing a sample beats
stalling the request that produced it; `OtlpHttpExporter::failed_batch_count()`
and `last_status()` separate "collector rejected us" from "collector was not
there". Sampling is a verdict on the trace id alone (`RatioSampler`), so every hop
of one trace agrees without a flag on the wire. `make_trace_pipeline` takes an
optional sink, which is how a test runs the configured pipeline without a
collector behind it. The keys and their bounds are in `docs/config_spec.md`
§2.6; a program that builds its own options can skip the INI and call
`make_trace_pipeline` directly.
