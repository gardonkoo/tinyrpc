# Multiplexing and interceptors

Two capabilities from [issue 40](https://github.com/gardonkoo/tinyrpc/issues/40) decide
whether every later one is a plugin or a kernel change: **connection multiplexing**
(item 1) and an **interceptor chain** (item 3). This document is the landing plan for
both. Streaming, compression, discovery and reflection are deliberately out of scope
here; section 5 says how they attach to what this plan leaves behind.

The plan is ordered by dependency, not by size: multiplexing first, because a retry,
an idempotency key and a per-call token all need a connection that can carry more than
one call at a time.

> **Status (2026-12-22): this is the plan, not a description of the tree.** Both
> capabilities landed (#40). What was built as written: the frame format and
> `request_id` as the correlation id, the per-connection in-flight window with read
> backpressure, the server's independent dispatch of every decoded frame, and a
> `Pending` table inside `RpcChannel` that keys replies on the id rather than on
> arrival order. What changed shape: **there is no serial mode and no version gate** —
> `negotiated_version() < 3` never existed, the tree speaks one protocol version, and
> one client path (`call_multiplexed()`) serves every call, bounded by
> `CLIENT_MAX_INFLIGHT_PER_CONNECTION`; and `ConnectionPool` still hands out an
> exclusive `ConnectionLease` per call, so the `acquire_shared()` of section 2.4 was
> not built. Multiplexing therefore shows up when several threads share one
> `RpcChannel`; through the facade, the pool's per-node cap remains the concurrency
> ceiling.

## 1. What the wire already gives us

The work is smaller than issue 40 implies, and the reason is that the frame format was
written with this in mind:

| Already in place | Where |
| --- | --- |
| `request_id` as a `u64` correlation id, echoed by the server | `codec/frame.hpp:227`, `rpc_server.hpp:1248` |
| Reserved stream message types (`STREAM_START` … `STREAM_CANCEL`) | `codec/frame.hpp:28-36` |
| `FrameFlags::END_STREAM` reserved | `codec/frame.hpp:38-46` |
| Version negotiation per connection with a `PING` range | `codec/frame.hpp:303-338`, `rpc_server.hpp:868-901` |
| One protocol version: the metadata block is part of it, `RPC_METADATA_MAX_SIZE` at 1 KiB | `constants.hpp:44-62` |
| Per-connection in-flight window (64) with read backpressure | `constants.hpp:80`, `net/connection.hpp:59-60`, `:168-173` |
| Server answers each frame independently, batch-flushing replies | `rpc_server.hpp:903-1035`, `net/connection.hpp` `send_frame` |

Two facts follow, and they are the whole design:

1. **The server is already multiplex-ready for unary calls.** It decodes every frame in
   a read burst, dispatches each one independently, echoes `request_id`, and stops
   reading when the in-flight window is full. Nothing in `handle_frame` assumes one
   request per connection.
2. **The client was not.** `RpcChannel` used to send a frame and then read until *its*
   id arrived (`rpc_channel.hpp:33-36`, `:184-195`), holding no pending table and no
   lock, so it could not be shared. What this plan proposed for that is section 2, and
   what shipped is the pending table plus one read role that hands ownership on: the
   channel is now shareable, and the "one in flight" assumption is bounded by the
   window rather than by a serial mode.

**So: no frame header change.** `request_id` becomes the stream identifier the spec
already calls a correlation id, and `RPC_FRAME_VERSION` (the header layout revision)
stays 1 forever.

## 2. Stage 1 — unary multiplexing on one connection

### 2.1 Wire contract

The wire contract is protocol version 1, the only version this build has:

```cpp
// The protocol version this build speaks, advertised in the PING that opens a connection.
inline constexpr std::uint16_t RPC_PROTOCOL_VERSION = 1;
inline constexpr std::uint16_t RPC_PROTOCOL_VERSION_MIN = RPC_PROTOCOL_VERSION;
inline constexpr std::uint16_t RPC_PROTOCOL_VERSION_MAX = RPC_PROTOCOL_VERSION;
inline constexpr std::size_t RPC_METADATA_MAX_SIZE = 1024;
inline constexpr std::size_t CLIENT_MAX_INFLIGHT_PER_CONNECTION = 64;
```


There is no ladder to climb. A version number is a promise about every frame it names,
made to a peer that somebody else runs, and this build has no such peer yet, so the whole
feature set — multiplexing, cancellation, the 1 KiB block — lives in protocol 1. An
addition a peer may ignore rides on a metadata tag, because the decoder already skips
unknown tags; only a change a peer cannot ignore, a new frame type or flag bit, earns the
next number, and the range widens in the same change that can answer every frame the new
number names.

Rules that make it a contract rather than a convention:

- **`request_id` is the stream id.** Client-minted, strictly increasing on a connection,
  never reused while any frame for it can still arrive. The usable space is
  `1 .. CLIENT_MAX_REQUEST_ID` (`constants.hpp:113`); a channel that would wrap while
  something is in flight fails the call with `RESOURCE_EXHAUSTED` instead of recycling
  an id.
- **Concurrency cap = 64 per connection**, the same number as
  `SERVER_MAX_INFLIGHT_PER_CONNECTION`. No advertisement is needed: exceeding it on the
  server side already stops reading, which shows up as latency and never as lost work.
  Matching the two numbers is what keeps that degradation mild; a client that wants more
  parallelism opens another connection through the existing pool.
- **`STREAM_CANCEL` means "forget request `<request_id>`"** and nothing else: no service
  name, no method name, empty payload, `END_STREAM` clear. It is only legal when the
  connection speaks the one protocol version, and the type is one of the already reserved
streaming values rather than a new one: a peer that cannot answer it replies
`UNSUPPORTED_FRAME_TYPE` (`codec/frame.hpp:424`) instead of misreading it.
- **No reply to a cancel.** The answer to a cancelled request is either the normal reply
  (already produced, the client drops it) or `RpcStatus::CANCELLED`.
- **The reserved `u16` at offset 6 stays zero.** It is a resynchronization check today
  (`codec/frame.hpp:395-397`); leaving it alone means a frame this build cannot
parse still fails loudly at a fixed offset.

### 2.2 Client: pending table and cooperative demultiplexing

`RpcChannel` keeps its synchronous `call()` signature and becomes thread-safe. No
background thread: the calling threads take turns being the reader, which keeps the hot
path at "one syscall pair per call" and gives TSan a small surface.

State added to the channel:

```cpp
struct Pending {
    std::mutex mutex;
    std::condition_variable ready;
    bool done = false;
    codec::RpcStatus status = codec::RpcStatus::OK;
    Buffer payload;
};

std::mutex send_mutex_;                       // id minting + one frame at a time
std::mutex pending_mutex_;
std::map<std::uint64_t, std::shared_ptr<Pending>> pending_;
std::mutex read_mutex_;                       // one reader at a time
bool reading_ = false;
std::map<std::uint64_t, Clock::time_point> cancelled_;  // replies to swallow
```

`call_once` becomes:

1. connect and negotiate as today, under a `connect_mutex_` (`ensure_connected` currently
   assumes a single caller);
2. `slot = std::make_shared<Pending>()`; `id = mint_id()`; insert into `pending_`;
3. encode and `send_all` under `send_mutex_` — one whole frame per critical section, so
   frames never interleave, only queue;
4. loop:

```cpp
for (;;) {
    std::unique_lock<std::mutex> lock(slot->mutex);
    if (slot->done) {
        return finish(slot);                      // move payload / map status
    }
    if (Clock::now() >= deadline) {
        abandon(id);                              // remove, maybe send STREAM_CANCEL
        return ErrorCode::CONNECTION_TIMEOUT;
    }
    if (!try_become_reader()) {                   // someone else is reading
        slot->ready.wait_until(lock, deadline);
        continue;
    }
    lock.unlock();
    const std::size_t delivered = read_and_dispatch_once();  // 0 or 1 frames
    drop_reader();
    if (delivered == 0) {
        continue;                                 // the reader hit its own deadline
    }
}
```

Two details carry the correctness:

- **The reader polls for the earliest deadline among all waiters, not its own.** The
  pending table is capped at 64 entries, so taking the minimum is a scan of at most 64
  integers per wait, and it is what lets a 100 ms call return on time while a 3 s call
  holds the read lock.
- **A reply for an unknown id is a protocol error.** The
  only legitimate unknown id is one this channel just abandoned, which `cancelled_`
  covers for a bounded window (2 × the call timeout). Anything else closes the channel
  and fails every waiter with `MALFORMED_FRAME`, because guessing would hide a peer that
  answers the wrong id.

Failure propagation: `close()` walks `pending_` and completes every slot with
`CONNECTION_CLOSED`; `fail_all(ErrorCode)` is the single exit for framing errors,
`send` errors and peer close. There is no second behaviour to fall back to: the channel has one call path, the one with
the pending table, because there is no earlier peer to stay compatible with.

### 2.3 Server: cancellation, and one map

Routing, dispatch, deadline checks and reply construction stay as they are. The addition
is a per-connection set of request ids that have been accepted and not yet answered:

```cpp
// connection.hpp — touched only on the reactor thread that owns the connection,
// so no lock: the cancel frame arrives on that thread, and an async completion
// already hops back to it before touching the connection.
std::set<std::uint64_t> outstanding_;
```

- `handle_frame` inserts `frame.header.request_id` where it currently calls
  `note_request_started()`, and `send_reply` erases it.
- A `STREAM_CANCEL` erases the id if present, sets the context's
  `cancelled` flag when the request is inside an async handler, and sends nothing.
  `RequestContext` grows `bool cancelled() const noexcept` backed by an atomic in
  `RequestContext::State`, so a long handler can bail out at a checkpoint instead of
  running to completion for a caller that is gone.
- A cancel for an id the connection never had is ignored: it is a race with a reply, not
an attack.

The existing behaviour that a *stale* request (deadline already passed on arrival) is
answered instead of dispatched (`rpc_server.hpp:965-978`) stays: it is the same waste
avoidance, one step earlier.

### 2.4 Client and pool integration

Not built as written; the status note at the top says what happened instead. Kept
because the reasoning is still the reasoning, and because a future `acquire_shared()`
would start here:

- `ConnectionPool` still hands out an exclusive `ConnectionLease`
  (`connection_pool.hpp:105`), which is why concurrency through the facade costs one
  socket each. The `acquire_shared()` below was never written, and neither was the
  `negotiated_version() < 3` gate it depended on: the tree has one protocol version, and
  `RpcChannel` multiplexes unconditionally.
- `ConnectionLease` is the single-call path, and `RpcClient::call_once` still takes a
  lease per call: the shared path lives one level down, in a channel several callers
  hold at once.

This is also where the connection-count win would show up: `CLIENT_MAX_CONNECTION_PER_NODE`
(64) would stop being the concurrency ceiling and become a floor for failure isolation.

### 2.5 Verification

| Gate | What it proves |
| --- | --- |
| Unit: two calls on one channel answered out of order | demux keys on id, not on arrival order |
| Unit: 64 in flight, 65th waits; server window never exceeded | cap and backpressure |
| Unit: caller A times out at 100 ms while B waits 3 s | earliest-deadline polling |
| Unit: reply for an abandoned id is dropped, not delivered | `cancelled_` window |
| Unit: unknown id closes the channel and fails all waiters | no silent misrouting |
| Unit: `negotiated_version() < 3` keeps one in flight, never sends cancel | degradation |
| TSan | the whole point of the pending table; the existing `gcc / tsan` and `clang / tsan` jobs cover it |
| Fuzz | extend `fuzz/fuzz_frame.cpp` with `STREAM_CANCEL` and version-gated frames; `fuzz_http` untouched |
| Benchmark | `bm_unary_echo_pipelined` already measures depth on one connection; re-baseline after the change and expect QPS per connection to rise and connections per node to fall |

### 2.6 Risks

- **Head-of-line on writes.** A 1 MiB request holds `send_mutex_` for its whole write;
  concurrent small calls wait. Accepted for now (the socket does the same), and the fix
  is chunking, which belongs to streaming (stage 3).
- **Fairness of the reader role.** A pathological caller with a far deadline can hold
  the read lock across several frames. Bounded by one frame per acquisition, which is
  why `read_and_dispatch_once` returns after a single frame.
- **Id reuse.** Handled by never wrapping while in flight, at the cost of
  `RESOURCE_EXHAUSTED` on an astronomically long-lived connection — cheaper than a
  wrong-delivery bug.
- **Allocation per call.** One `shared_ptr<Pending>` per call. It is the price of not
  holding a lock while waiting; measured against a syscall pair per call it is noise.

## 3. Stage 2 — interceptor chain

> Status: shipped. The chain, `CallContext` and its completion hooks are in
> `rpc/interceptor.hpp`; the hook contract is in
> [`extensibility.md`](extensibility.md#9-interceptor-and-retry-spi) and the lifecycle
> guarantees the hooks rest on are in
> [`rpc_usage.md`](rpc_usage.md#handler-exceptions-and-call-lifecycle). The sections below
> are the landing plan as written, kept for the reasoning rather than as an API reference.

The chain is the mount point the rest of issue 40 needs: auth, audit, per-call metrics,
retry-visible attributes and idempotency all become links instead of edits to the call
path.

### 3.1 Server seam

```cpp
struct ServerCallContext {
    std::string_view service;
    std::string_view method;
    codec::FrameMetadata& metadata;    // mutable: a link may add a tag
    BufferView request;
    std::uint64_t connection_id = 0;
    std::uint64_t request_id = 0;
    RequestContext* async_context = nullptr;   // null for a synchronous handler
    std::map<std::string, std::string> attributes;   // per-call scratch, not on the wire
};

using ServerNext = std::function<Expected<Buffer>()>;
using ServerInterceptor = std::function<Expected<Buffer>(ServerCallContext&, const ServerNext&)>;
```

- `RpcServer::Options` grows `std::vector<ServerInterceptor> interceptors`, and
  `register_service` accepts optional per-method links. The chain is composed **once per
  (service, method)** at registration, so a call pays one indirect call per link instead
  of rebuilding closures.
- One helper `invoke_chain(entry, context)` is called from exactly two places: the
  synchronous path at `rpc_server.hpp:1013` and the async worker at
  `rpc_server.hpp:992-1005`. Everything else — deadline check, span, metrics — stays
  outside the chain, because a link should not be able to change what the server counts.
- Ordering: routing → span start → chain → handler. Routing comes first so a link can
  key a policy on the method; unknown-service refusals stay outside the chain, because
  there is no method to authorize.
- Errors compose the way the rest of the codebase already does: a link returns
  `Expected<Buffer>`, its error maps through `to_rpc_status` (`codec/frame.hpp:194`), and
  the existing reply path turns it into a status frame. No new error type.

The first three links this repository needs, in order: **auth** (verify the token tag,
set the caller identity in `attributes`), **audit** (one line per call including
`request_id`, identity and outcome), **rate limit** (reuse `governance::TokenBucketRateLimiter`
keyed by the identity rather than by IP, which is what makes it per-caller instead of
per-socket).

### 3.2 Client seam

```cpp
struct ClientCallContext {
    std::string_view service;
    std::string_view method;
    codec::FrameMetadata& metadata;
    std::uint32_t timeout_ms = 0;
    std::uint32_t attempt = 1;          // 1-based, set by the retry link
    std::map<std::string, std::string> attributes;
};

using ClientNext = std::function<Expected<Buffer>()>;
using ClientInterceptor = std::function<Expected<Buffer>(ClientCallContext&, const ClientNext&)>;
```

Placement inside `RpcClient::call` matters and is not free to move later:

```
call
 └─ retry link            (reruns selection and the whole attempt)
     └─ balancer select   (existing)
         └─ breaker allow (existing)
             └─ rate limiter (existing)
                 └─ client chain            ← per attempt
                     └─ pool acquire → channel call
```

The chain is per attempt so a token refreshed between attempts is actually used, and the
retry link is outside the balancer so a second attempt can pick another node.

### 3.3 Metadata tags that a link needs

Three new tags next to the existing ones (`codec/frame.hpp:55-59`), each within the `u8`
entry length:

| Tag | Value | Notes |
| --- | --- | --- |
| `AUTH_TOKEN = 4` | opaque, ≤ 255 B | verified by the auth link; a JWT fits |
| `IDEMPOTENCY_KEY = 5` | 16 B | stays out of the payload so a retry is a transport concern |
| `CALLER_IDENTITY = 6` | opaque, ≤ 64 B | written by the server's auth link for the audit link, stripped before the handler sees it |

The block cap is `RPC_METADATA_MAX_SIZE`, 1 KiB for every connection: three fixed size
entries need 44 bytes and a credential or a dedup key a couple of hundred, so the ceiling
is what a peer may send rather than a per-version table. `decode_metadata` and the frame
decoder take the bound as a parameter defaulted from that constant, so a receiver that
wants a tighter cap for a confined peer passes its own number rather than forking the
decoder.

### 3.4 Idempotency and retry

Both are links, both need one decision that is easy to get wrong:

- **Retry** (`RpcClientOptions::retry`): default 3 attempts, exponential backoff
  50 ms × 2 with full jitter capped at 500 ms, and it retries **only** `OVERLOADED`,
  `RESOURCE_EXHAUSTED`, `CONNECTION_CLOSED` and `CONNECTION_TIMEOUT`, and **only** when the
  call is declared
  idempotent or carries an idempotency key. Retrying `DEADLINE_EXCEEDED` is pointless —
  the budget is already spent — and retrying a non-idempotent call turns one failure into
  two effects. The facade's loop adds one case the link cannot see: an attempt whose frame
  never reached the socket wrote nothing, so a backend failure there is repeated even
  without a declaration. The caller's timeout bounds the whole call rather than each
  attempt.
- **Idempotency store** (server, optional per service): key `(service, method, key)`,
  LRU capped at 4096 entries with a 10-minute TTL, storing the outcome so a retry
  replays the first answer instead of running the handler again. Only handlers
  registered as idempotent consult it; for the rest the key is ignored, because replaying
  a non-idempotent handler is worse than running it twice. The honest limit: this is
  "deduplicated within the window on this process", not exactly-once — say so in
  `docs/security.md` rather than implying a guarantee.

## 4. Compatibility matrix

| Client | Server | Behaviour |
| --- | --- | --- |
| ≥ 3 | ≥ 3 | multiplex 64, cancel, 1 KiB metadata, interceptors |
| ≥ 3 | 2 | one in flight, no cancel, 256 B metadata — the version check alone decides |
| 2 | ≥ 3 | unchanged from today |
| any | any, no overlap | `UNSUPPORTED_VERSION` from the PING answer, before a request is written |

Non-negotiable rules, all enforced by the wire contract rather than by a config flag:

- `RPC_FRAME_VERSION` stays 1; a new revision means a new header layout, and there is
  none.
- The reserved `u16` stays zero.
- A frame the build cannot parse fails on the spot; there is no second code path that
would send one.
- A peer that rejects a frame fails at a fixed offset with `MALFORMED_FRAME` or
`UNSUPPORTED_FRAME_TYPE`, never silently.

## 5. Where the later items attach

| Later item | Attaches at | Why it works without another kernel change |
| --- | --- | --- |
| Streaming | `STREAM_START/MESSAGE/END` with `request_id` as stream id, `END_STREAM` as the last-message flag | the demux table from stage 1 is already keyed by that id |
| Flow control | per-stream window carried in a metadata tag per `STREAM_MESSAGE` | the metadata block is already variable and bounded |
| Compression | `FrameFlags::COMPRESSED` plus an algorithm tag | one flag bit is still free, and the body is already self-delimiting |
| Per-IP limiting / audit | server chain links | the identity is already in `attributes` |
| Discovery / reflection | client link + a server service registered like any other | the registry is a map, and reflection is a method |

## 6. Delivery plan

Five pull requests, each one green on its own:

| # | Scope | Rough size | Gates it must pass |
| --- | --- | --- | --- |
| 1 | one protocol version, the decode bound it drives, golden-byte tests | ~300 lines | all existing |
| 2 | client pending table + cooperative demux + `fail_all`, tests above | ~700 lines | + tsan, + fuzz |
| 3 | server `outstanding_`, `STREAM_CANCEL`, `RequestContext::cancelled()`, and the client sending the cancel it can already route | ~400 lines | + fuzz (`fuzz_frame`) |
| 4 | server + client interceptor chains, auth/audit/limit links, tests | ~500 lines | all |
| 5 | retry policy + idempotency store, docs (`security.md`, `README`), benchmark re-baseline | ~600 lines | + benchmark |

Stages 1–3 are one architectural change and should not be split across a release;
stages 4–5 are additive and can ship in any order after 3.

## 7. Non-goals of this plan

- No per-channel background thread. Cooperative demultiplexing keeps the call path free
  of a scheduler and keeps the TSan surface small; a dedicated reader thread is a
  throughput optimisation to revisit only if the benchmark says the reader role is
  contended.
- No change to the payload length limits, the retry-free server, or the admin plane.
- No exactly-once claim: dedup is bounded by the TTL and the process, and the docs will
  say so.
