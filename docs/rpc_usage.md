# RPC usage

Writing services and calling them: the IDL compiler and its generated types,
the `RpcServer` and `RpcChannel` surfaces, the client connection pool and
facade, and the asynchronous logger. Wire-level contracts are in
[wire_protocol.md](wire_protocol.md) and [multiplexing_and_interceptors.md](multiplexing_and_interceptors.md).

## IDL compiler

`idlc` parses a `.idl` file and emits a typed header: one `enum class` per enum,
one struct per message, plus `descriptor()`, `to_message()`, `from_message()`
and `encode()` / `decode()` helpers driven by the descriptors.

Service definitions can additionally be split into a client stub header and a
server interface header, so the two sides only compile their own half:

```bash
build/gcc/release/tools/idlc/idlc \
    --input echo.idl \
    --output echo.idl.hpp \
    --client-output echo.idl.client.hpp \
    --server-output echo.idl.server.hpp \
    --namespace demo::echo
```

`--output` holds the message types; the service headers include it (by default
the base name of `--output`, or an explicit `--include`). The generator spells out
the type of every message field, so a `Schema` that reaches it with a `MESSAGE`
field - or a map whose value is a message - naming no descriptor is refused with
`IDL_UNKNOWN_TYPE` before anything is written. The parser never produces such a
schema, since `resolve_type` answers `IDL_UNKNOWN_TYPE` first; this guards a
`Schema` assembled or edited by hand. The client header
declares `<Service>Client` with one typed method per `rpc`, taking a
`Call(service, method, request) -> Expected<Buffer>` callback so the transport
stays outside the generated code. The server header declares the abstract
`<Service>` interface plus `<Service>Dispatcher`, which decodes the request,
calls the implementation, encodes the response, and returns
`METHOD_NOT_FOUND` for unknown methods.

`stream` may mark the request, the response, both or neither, which covers the
four shapes of a method. A streaming method changes what is generated: the
client header grows `open_<Method>` (taking the first message for a
client-streaming or unary request), `send_<Method>` and `recv_<Method>` over an
`idl::MessageStream`, and the server header grows a `dispatch_stream` plus a
`virtual Expected<void> <Method>(idl::MessageStream&)` in the interface. Both
sides bind through `register_with(server)`, one entry point that registers the
service once whatever mix of methods it has. The streaming forms reuse the
existing `STREAM_*` frames.

At runtime the generated code needs the schema built from the same IDL:

```cpp
tinyrpc::idl::Schema schema;
tinyrpc::Expected<void> parsed = tinyrpc::idl::parse_idl(echo_idl_text, schema);

demo::echo::EchoRequest request;
request.text = "hello";
request.count = 42;

tinyrpc::Buffer wire;
demo::echo::encode(request, schema, wire);
demo::echo::EchoRequest decoded;
demo::echo::decode(wire.view(), schema, decoded);
```

Messages are emitted in dependency order so nested messages are stored by
value. Cyclic message graphs are rejected with `IDL_CYCLIC_MESSAGE`; model
recursive data with `repeated` or a hand written descriptor instead.

### Proto2 and proto3

A document may declare `syntax = "proto2";` or `syntax = "proto3";`; omitting
the declaration keeps the original proto2 rules.

- **Labels and presence.** Proto2 requires an explicit label on every field and
  accepts `required`, `optional` and `repeated`. Proto3 accepts `optional` and
  `repeated`, rejects `required`, and treats an unlabelled scalar or enum as
  implicit-presence: zero values are omitted on the wire and decode back to the
  default. Message fields always have explicit presence. Repeated scalar and
  enum fields are packed by default in proto3 and unpacked in proto2, and an
  explicit `[packed = false]` overrides either default.
- **Nested declarations and qualified names.** Messages and enums may be
  declared inside a message. Type names resolve from the enclosing scope
  outward, accept `Outer.Inner` and package-qualified forms, and an absolute
  name starts with `.`. `Schema::find_message()`, `find_enum()` and
  `find_service()` accept the same qualified names. The C++ generator flattens
  nested types to `Outer_Inner` while keeping the dotted IDL name in `kIdlName`.
- **Proto2 default values.** `[default = ...]` is accepted on proto2 scalar,
  enum and string fields and validated at build time (range, enum member,
  type compatibility). Repeated fields, messages, maps and all proto3 defaults
  are rejected. Generated optional fields get a `<field>_or_default()` accessor
  that reads the declared value when the field is absent.
- **Imports.** `import public "x.idl";` re-exports the imported declarations
  transitively; a plain import is visible only to the file that issues it.
  `import weak "x.idl";` ignores a missing file (a present file loads
  normally). Import cycles, missing strong imports and mismatched packages
  still fail with `IDL_IMPORT_FAILED` / `IDL_DUPLICATE_SYMBOL`.
- **Extensions and groups (proto2).** `extensions 100 to 199;` declares an
  extension range, and `extend Target { optional int32 x = 100; }` adds
  validated extensions to a message (`MessageDescriptor::extensions()`).
  `optional group Name = 1 { ... }` declares a synthetic nested message and a
  lowercase field, encoded with the group wire types (`START_GROUP` /
  `END_GROUP`). `extend`, `extensions` and `group` are rejected in proto3.
- **Unknown fields and enum values.** The codec preserves unknown field numbers
  (including unknown groups) as raw bytes in `DynamicMessage::unknown_fields()`
  and re-emits them on encode; an unknown enum value on a proto3 enum field is
  kept as its `int32` bit pattern instead of being dropped.

Options in `[...]` are parsed permissively (custom parenthesized options,
aggregate values, `packed`, `default`, `allow_alias`). Field numbers in the
protobuf-reserved `19000..19999` range are rejected, enum aliases require
`option allow_alias = true;`, and proto3 enums must start with a zero value.
The IDL error codes now run through `IDL_INVALID_ENUM_VALUE` (151).

One option is not only tolerated but acted on: `[borrowed = true]` on a `string` or
`bytes` field decodes it into a view of the request bytes instead of a copy of them.
What that buys and what it forbids is in *Answering without a copy* below.

### Retiring fields: `reserved`

A field number or name that has been deleted from a message cannot be reused:
an old peer will still encode it, and the two meanings collide on the wire. The
IDL says so explicitly, and the parser refuses to build a schema that reuses
either:

```idl
message EchoRequest {
    optional string text = 1;
    reserved 2, 9 to 11, 100 to max;
    reserved "legacy_count", "retired_note";
}

enum Status {
    reserved -3 to -1, 7;
    reserved "UNUSED";
    OK = 0;
    FAILED = 1;
}
```

`reserved` takes either numbers or quoted names in one statement, never both
(`IDL_SYNTAX_ERROR`). Numbers accept `N`, `A to B` and `A to max`, where `max`
is the field number cap for a message and `INT32_MAX` for an enum. A span that
leaves the legal range, or whose end precedes its start, is
`IDL_INVALID_FIELD_NUMBER`; a field, oneof or enum value that lands on a
reserved number or name, and two overlapping spans, are
`IDL_RESERVED_CONFLICT`. The tags are visible at runtime as
`MessageDescriptor::is_reserved_number()` / `is_reserved_name()`, which is what
a proxy needs to recognise a retired field instead of passing it through.

### Splitting a schema: `import`

A document may import another file's declarations. Every `import` sits above
the first declaration of the file that issues it, and paths are resolved
relative to that file:

```idl
package demo.echo;

import "common/base.idl";
import "common/status.idl";

message EchoRequest {
    required Base meta = 1;
    optional Status status = 2;
}
```

`idlc` resolves the tree on its own, so a split schema generates one header just
like a single file. From code, `parse_idl_file(path, schema)` does the same;
`parse_idl` keeps its one-document form. One import is read once no matter how
many files reach it (a diamond is not a duplicate), a cycle is
`IDL_IMPORT_FAILED`, a missing file is `IDL_IMPORT_FAILED`, a chain deeper than
`IDL_MAX_IMPORT_DEPTH` (8) is `IDL_IMPORT_FAILED`, and two documents that
declare different packages are `IDL_DUPLICATE_SYMBOL`. The size of one document
is capped by `IDL_MAX_SOURCE_SIZE`, the tree by `IDL_MAX_IMPORT_COUNT`.

An import may not leave its tree. `parse_idl_file(path, schema)` confines every
import to the directory of `path`, so a document can split itself up but cannot
name `/etc/passwd` or `../outside.idl`: both are `IDL_IMPORT_FAILED`, and so is
any request that starts at the filesystem root. A tree wider than one directory
states its root with `LoaderOptions::import_root` (from `idlc`, `--import-root`),
and every import has to resolve below it. The root is a boundary, not a sandbox:
anything below it is readable by every document in the tree, and a symlink is
followed like any other path, so hand the loader a directory whose contents the
document is allowed to see.

## IDL map and oneof

### `map<K, V>`

Maps are declared with `map<key_type, value_type>`. On the wire a map is a
repeated synthetic entry message: each entry is length-delimited and carries
`key = 1` and `value = 2`, matching the protobuf map layout.

```idl
message Catalog {
    map<string, int32> counts = 1;
    map<int32, string> names_by_id = 2;
    map<string, EntryMeta> metas = 3;
}
```

- Key types are the scalar integral types and `string`; messages, enums,
  `bytes`, `float` and `double` are rejected by the parser with
  `IDL_INVALID_MAP_KEY_TYPE`.
- On decode, entries sharing a key are deduplicated: the later entry on the
  wire overwrites the earlier one (last-wins). An empty map serializes to
  nothing. The number of entries is bounded by `MESSAGE_MAX_MAP_ENTRIES`.

### `oneof`

A `oneof` groups fields that are mutually exclusive. Every member keeps its
own field number, and only the active member is serialized.

```idl
message Choice {
    oneof payload {
        int32 id = 1;
        string name = 2;
        EntryMeta meta = 3;
    }
}
```

- Setting one member clears the rest. On the decode side, when a second member
  of the same oneof appears, the previously active member is cleared and the
  new member wins (last-wins on the wire).
- Members cannot be `repeated` or `required`, and a map cannot be a oneof
  member.

## Logging

```cpp
#include <tinyrpc/tinyrpc.hpp>

tinyrpc::log::logger().set_level(tinyrpc::log::Level::DEBUG);
TINYRPC_LOG_INFO("listening on port %d", 9000);
TINYRPC_LOG_ERROR("backend %s failed", node.c_str());
```

Records are formatted on the caller thread and written by one background thread.
The global logger starts on first use; `TINYRPC_LOG_DISABLE` removes the calls at
compile time. Call `tinyrpc::log::logger().flush()` before aborting or when a test
must observe the sink immediately.

## RPC server and client channel

```cpp
#include <tinyrpc/tinyrpc.hpp>

tinyrpc::DefaultReactor reactor;
reactor.open();
tinyrpc::rpc::RpcServer server(reactor);
server.register_service("Echo", [](std::string_view method, tinyrpc::BufferView request) {
    tinyrpc::Buffer reply;
    reply.append(request);
    return reply;  // Expected<Buffer>
});
server.start("127.0.0.1", 9000);
// reactor.run() on its own thread

tinyrpc::rpc::RpcChannel channel("127.0.0.1", 9000, 3000);
tinyrpc::Buffer payload;
payload.append(std::string_view("ping"));
auto reply = channel.call("Echo", "Echo", payload.view());
```

`RpcServer` sits on top of `ConnectionManager`: it routes `UNARY_REQUEST`
frames by service name, decodes the method from the registered handler, maps
handler errors onto `RpcStatus` values and answers with the same request id.
Frames it cannot route close the connection, empty or duplicate service names are
rejected, and the service table is capped by `SERVER_MAX_SERVICE_COUNT`. It also
exposes request, failure and connection counters for metrics.

`RpcChannel` is the synchronous client half: it lazily connects with the
configured timeout, negotiates the protocol version (see below), writes one
framed request, reads until a complete `UNARY_RESPONSE` with the matching request
id arrives, maps the response status back to an `ErrorCode` and returns the
payload. Timeouts, malformed frames and peer closes drop the connection, and the
next attempt dials again: the connection is established inside the attempt rather
than once per call, so a retry link above the channel can recover from a peer that
hung up without the caller repeating anything. Both ends are single threaded; run
the reactor on its own thread when a caller also uses a channel in the same process.

### TLS

Both halves take the handle the servers take, built from the `[tls]` section:

```cpp
const auto assembly = tinyrpc::tls::make_assembly(document, "tls");  // document already parsed
if (!assembly) {
    return assembly.error();  // enabled, and this binary or its provider refuses what it says
}

tinyrpc::rpc::RpcServer::Options options;
options.tls = assembly.value();                    // every accepted connection
tinyrpc::rpc::RpcServer server(reactor, options);

tinyrpc::rpc::RpcChannel channel("10.0.0.7", 9000, 3000);
channel.set_tls(assembly.value());                 // every dial, including the ones after a drop
```

`enabled = false` is a value and means plaintext, with `describe()` still printing the settings the
operator wrote; `enabled = true` this binary cannot honour is an error out of `make_assembly`
rather than a quiet downgrade. `RpcChannel` also still takes
`set_transport_factory(make_transport_factory(context))`, and a channel told both that and an
assembly refuses the first dial with `INVALID_ARGUMENT` -- and the server refuses to construct
at all -- instead of letting one of the two win: both answer where the record layer comes from.

A reload through any copy of the assembly reaches every surface sharing it. The next connection --
accepted or dialed -- reads the new snapshot, while connections already up keep the context they
handshook with. Certificates, trust, timeouts, ALPN and `server_name` may change; `enabled`,
`provider` and `role` may not, and a reload that would change one is rejected rather than half
applied, because a process that encrypts new connections while old ones run in the clear is in a
state no configuration file describes.

A client assembly carries one peer: SNI, ALPN and host verification live inside the context it
built, so the dial it serves has to reach the `server_name` it was configured for. `resolve_tls`
answers that by resolving the dialed address and the configured name and accepting the dial when
their addresses intersect; a name that does not resolve is refused. `docs/http_usage.md` states
the whole rule, the address-literal case included, and the two guides do not drift on it.

### Version negotiation

A `PING` frame carries a protocol version range and nothing else, so a peer can
settle on a version before the first request instead of failing halfway through
a session. Both directions use the same four byte payload, `{
    min u16, max u16}`
little endian:

- the client offers `RPC_PROTOCOL_VERSION_MIN..RPC_PROTOCOL_VERSION_MAX` and
  reads the server's range from the answer;
- the server answers `OK` with its own range when the ranges overlap, and
  `NOT_SUPPORTED` when they do not — the payload still carries its range, so
  the caller can report what the server speaks;
- a PING with a wrong sized payload or with a service or method name is answered
  `INVALID_REQUEST`.

Both sides derive the version they will use as the top of the overlap, so a
client and a server that each speak several versions agree on the newest one
they share. Today both ranges are `1..1`: there is one protocol version, so
nothing is negotiated down and no code path branches on the result. The
mechanism stays because it is the part that cannot be added after the fact, and
because a later revision turns an optional payload feature on by widening the
range rather than by changing the header.

Protocol version 1 carries the metadata block, which is the context of one
request outside the payload: an absolute deadline, a trace id and a span id.

```cpp
tinyrpc::codec::TraceId trace_id{};  // 16 bytes, W3C traceparent width
channel.set_trace_context(trace_id, /*span_id=*/0x99);
// Every call now also sends deadline = now + its own timeout budget.
```

`RpcClient` does the same thing per call rather than per connection: the ids of the
call it is making go into that request's metadata block, so a channel shared by every
call in flight never holds one caller's ids for another to pick up. Setting them on a
channel is still the default for a channel one caller owns outright.

The block is a few TLVs in front of the routing names, so a frame without one is
byte for byte the version 1 shape, and a version 1 server never sees the flag:
the channel only sets it once the negotiated version reaches 2. On the server the
metadata drives deadline enforcement: a request already past its deadline is
answered `DEADLINE_EXCEEDED` without being dispatched, and a call that is still
running when the deadline passes is cut off by a wheel timer that answers through
the same reply-once gate, so the caller stops waiting and the connection window
slot comes back without waiting for the handler to return. A handler that answers
late is not immune to the deadline either: the wheel tick is coarser than a short
deadline, so a reply that reaches the reply-once gate after the deadline has passed
is answered `DEADLINE_EXCEEDED` instead of `OK`. Async handlers read the trace ids
through `RequestContext::metadata()`.

The ids are not decorative: every request scoped log line ends with
` trace=<32 hex> span=<16 hex>` when the peer sent them, so one `grep` follows a
request through a log. A handler that calls another service forwards the context
and keeps the trace:

```cpp
server.register_async_service("Relay", [&upstream](RpcServer::RequestContext ctx, Buffer req) {
    upstream.set_trace_context(tinyrpc::codec::child_metadata(ctx.metadata(), 0x31));
    ctx.reply(upstream.call("Backend", "Query", req.view()));
});
```

`child_metadata()` keeps the trace id and replaces the span id, which is what
makes the second hop a child of the first instead of a new trace.

### Carrying a trace across implementations

The native frame carries the ids in binary form, and only a peer built from
these headers reads them. A gateway, a proxy or a service written against another
library joins a trace through W3C Trace Context instead, so both non-native
transports read and write that pair:

```cpp
tinyrpc::trace::TraceParent parent;
if (const auto received = tinyrpc::trace::parse_traceparent(value);
    received.has_value()) {
    parent = *received;                        // trace id, span id, sampled flag
}
tinyrpc::trace::ScopedTraceParent scope{parent};   // ambient for this thread
client.set_trace_context(parent.trace_id);  // or name it per call
```

- `trace::parse_traceparent` / `trace::format_traceparent` speak the header, and
  `inject_traceparent` / `extract_traceparent` move the pair on and off any header
  list. A value that does not parse -- a version of `ff`, a width that is not 55,
  an id of all zeros, uppercase hex, a separator out of place -- is ignored rather
  than refused: a malformed tracing header costs the trace and never the call.
- A gRPC request that arrives with `traceparent` is served under that trace. The
  bridge consumes the pair (a handler does not see it as a peer header),
  `CallContext::metadata()` carries the trace id and this hop's own span id, and
  the exported span names the caller's span as its parent: one hop is two spans
  joined by a link, not one id shared by both ends.
- A client puts the context it is inside on the next hop without being told.
  `HttpClient` writes `traceparent` (and `tracestate`) on the requests it builds,
  and `rpc::GrpcClient` does the same for a gRPC call;
  `rpc::GrpcCallOptions::trace_parent` names one explicitly for a caller that is
  not inside a scope. A header the caller set wins over the ambient one, because
  two `traceparent` values on one request are a context a receiver is entitled to
  discard.
- `tracestate` rides along verbatim and is never interpreted; it is dropped when it
  exceeds 512 bytes or carries a control character.
- The native path is unchanged: a peer that speaks only the binary ids keeps
  working, and both forms describe one trace when a process speaks both.

A PING never enters the request path: it allocates no worker task, takes no
in-flight slot, is not counted in `tinyrpc_rpc_requests_total` and does not
appear in the latency histograms. `RpcChannel::negotiated_version()` returns the
agreed number, empty until the first successful negotiation and after `close()`.
The channel negotiates once per connection, and a rejection surfaces as
`UNSUPPORTED_VERSION` from `call()` without a request ever being written.

A server can also own a reactor pool instead of borrowing one reactor:

```cpp
tinyrpc::rpc::RpcServer server(4);              // 4 reactors, 4 threads
server.register_service("Echo", handler);
server.start("127.0.0.1", 9000);                // one listener, round-robin dispatch
server.start_background();                      // one run() thread per reactor
// ...
server.stop();                                  // stops the reactors and joins
```

A single listener is registered on the first reactor and every accepted
connection is handed to the next reactor in round-robin order. All reactors share
one immutable service table published behind an atomic pointer: lookups never
take a lock, and a handler never runs under the registry lock. `accepted_count()`
and `accepted_count(index)` expose the per endpoint accept counters for metrics.
The single reactor constructor remains for callers that drive `reactor.run()`
themselves.

### Async services

A handler that blocks on a database or another service keeps the reactor busy,
so a server can own a worker pool and run those handlers off the reactor thread:

```cpp
tinyrpc::rpc::RpcServer::Options options;
options.worker_count = 4;                      // 0 (default) keeps everything on the reactor
tinyrpc::rpc::RpcServer server(reactor, options);

server.register_async_service(
    "Lookup", [](tinyrpc::rpc::RpcServer::RequestContext context, tinyrpc::Buffer request) {
    tinyrpc::Buffer reply;
    // ... work that may block ...
    context.reply(reply);  // hops back to the connection's reactor
    });
```

The context owns the service and method names and the request bytes, because the
frame's views point into the connection read buffer. `reply()` is idempotent:
the second answer for one request is dropped, so a handler may answer from both
its success and its error path. Passing an `ErrorCode` replies with the matching
`RpcStatus`; a context dropped without a reply leaves the caller waiting until
its own deadline, so every handler must answer. Answering is not what ends the
call, though: a cancelled, closed, retired or expired call has already settled,
and a later `reply()` writes nothing instead of a second frame. See
[Handler exceptions and call lifecycle](#handler-exceptions-and-call-lifecycle).

The pool is sized exactly to `worker_count` (`min_workers == max_workers`); its
queue capacity and idle timeout come from `Options::workers`
(`ThreadPool::Options`). A full queue answers `RESOURCE_EXHAUSTED` instead of blocking
the reactor, and `register_async_service` on a server built without workers is
refused with `INVALID_ARGUMENT` rather than silently running on the reactor
thread. `shutdown()` drains in-flight async requests just like synchronous ones;
`stop()` does not. Latency observations for async services cover queueing plus
the handler.

One connection can have `SERVER_MAX_INFLIGHT_PER_CONNECTION` (64) requests
inside the pool at a time. At the cap the server stops reading from that
connection, so the peer is pushed back by TCP instead of queueing unbounded work
for one socket, and each answer releases one slot. Requests are never dropped
because of the window; synchronous handlers do not take slots at all.

#### A service with a pool of its own

One pool means one queue: a slow service that fills it answers everyone else with
`RESOURCE_EXHAUSTED`. A service can be given its own pool instead:

```cpp
tinyrpc::rpc::RpcServer::Options options;
options.worker_count = 4;                        // the default pool, for everything else
options.service_workers = {{"Report", 2}, {"Import", 1}};
```

Each listed service gets `min_workers == max_workers == n` and a queue of
`n * THREAD_POOL_QUEUE_PER_WORKER` slots, and `dispatch_async` / stream dispatch
pick it by service name; a service that is not listed keeps using the default
pool. The isolation unit is the service, not the method: threads multiplied by
method count would exceed any sensible process budget, and methods of one
service usually share the same downstream. The table is validated at `start()`
and refused with `INVALID_ARGUMENT` rather than trimmed — at most
`SERVER_MAX_SERVICE_POOL_COUNT` (4) services, each size 1..
`THREAD_POOL_MAX_WORKER_COUNT`, non-empty names, and only on a server that
actually has workers. `publish_metrics` adds `tinyrpc_rpc_pool_pending{service}`
and `tinyrpc_rpc_pool_rejected_total{service}` for each isolated pool.

#### Where a new connection lands

With several reactors the listener accepts on the first one and hands each
connection to a reactor in turn. `Options::accept_weighted = true` replaces that
with the smallest current cost, where a connection counts one and a live stream
counts `RPC_ACCEPT_STREAM_WEIGHT` (2), because a stream moves bytes for its whole
duration. A tie falls back to the round robin cursor, so the spread stays
reproducible. Only accept is weighted: an established connection is never moved.
The default is `false`, which keeps the previous behaviour.

`Options::accept_shadow = true` scores the pool on every accept and counts how
often that pick differs from the round robin one, while still placing by round
robin. It exists to answer one question before switching weighting on: how far is
this pool from wanting it. Read `accept_comparisons()` and `accept_divergences()`,
or `tinyrpc_rpc_accept_divergence_total{outcome=...}` from a scrape. A ratio near
zero means round robin already spreads the load and weighting would buy nothing but
a score read per accept; a ratio that keeps climbing means peers cluster on the
reactors the cursor keeps feeding. `tinyrpc_server_reactor_load{endpoint,reactor}`
is the same cost weighting ranks by, so a change can be read back instead of
guessed at. Setting both options is allowed and redundant: weighting is the
authority, and the comparison is still counted -- against the cursor -- so the ratio
then reads how much weighting moved, rather than dropping to zero and looking like a
server that placed nothing.

#### Replies without a second buffer

`register_in_place_service` (and the generated `dispatch_into` /
`register_in_place_with`) gives the handler a `Buffer&` to encode into. With no
interceptor attached that buffer belongs to the connection and keeps its
capacity between requests, so a steady reply stream allocates once per connection
instead of once per request; `send_reply` takes a view, so the storage is not
handed away. With an interceptor chain the buffer belongs to the chain instead,
because a link may replace the payload that reaches the peer.

A local call takes the same answer from its caller: `invoke_unary_into` writes the
reply into a buffer the caller keeps, so a gateway that fans calls out hands the
same one back each time and only the first reply grows it.

What the two shapes cost, counted at the allocator rather than read off the code
(`bm_local_echo_allocations_*`, 64-byte echo, server side, transport out of the
picture):

| Shape | Allocations per reply | Cost per call |
| --- | --- | --- |
| `Handler` returning `Buffer`, read through `invoke_unary` | 2 | 107 ns |
| `InPlaceHandler`, read through `invoke_unary_into` | 0 | 62 ns |

Two allocations and not one: a `Buffer` reaching storage for the first time
allocates the storage control block and the bytes separately. Both are
per-request when the reply is returned by value, and both are per-buffer when the
reply is written in place. The absolute times belong to the machine that recorded
`bench/baseline.json`; the allocation counts do not move, and both cases are in
the gate, so the current pair is always in the benchmark report.

Which to choose:

| Situation | Reach for |
| --- | --- |
| The reply is built once and handed back; call rate is modest | `Handler`. Nothing to keep, nothing to clear |
| The server answers a steady stream: a connection, a gateway loop | `InPlaceHandler` / `invoke_unary_into` |
| A link in the chain may replace the payload | Either. An in-place handler then writes into a buffer the chain owns, so what is saved is the hand-off, not the allocation |
| The service is generated from an IDL | `register_in_place_with`, and annotate the fields a handler only reads with `[borrowed = true]`: the reply buffer is then not the only thing that stops costing an allocation |

Two rules come with the in-place shape. The reply is a view of the buffer, so it is
valid until the next call rather than until the caller is done with it. And a
handler that fails after writing part of a reply leaves nothing behind: the buffer
is cleared before the handler runs and again if it fails, so a caller that ignores
an error cannot send those bytes under the next request's id.

The IDL stub decodes the request into a message and builds the response as one, so a
generated service has more to allocate than the reply buffer. It is counted the same
way (`bm_idl_reply_allocations_*`): a 64-byte echo that owns both of its string fields
costs eight allocations per reply, and four when the field it passes through is
annotated `[borrowed = true]`. See *Answering without a copy* below.

`examples/in_place_echo.cpp` registers both shapes of the same echo and answers two
calls through each, so the buffer a reply lives in can be watched rather than
imagined.

#### Answering without a copy: a borrowed field

A `string` or `bytes` field annotated `[borrowed = true]` decodes into a view of the
request bytes instead of a copy of them, so a handler reads what the frame already
holds:

```idl
message EchoRequest {
    required string text = 1;
    optional string note = 2 [borrowed = true];
}

service EchoService {
    rpc Echo(EchoRequest) returns (EchoRequest);
}
```

The generated struct carries `std::optional<std::string_view>` for `note` where `text`
is a `std::string`, and the stub fills it with the bytes it decoded rather than with a
copy. The option is refused where it cannot mean anything: on a `repeated` field, on
any type but `string` or `bytes`, and beside `[default = ...]` (`IDL_SYNTAX_ERROR`).

The view is a view of the request. It is valid while the payload it points into is
alive, which for a generated service is the length of the call: a handler that keeps
the view past its answer, or returns a message that still points into the request,
holds bytes nobody owns any more. A reply is encoded before the request is released,
so returning the view as part of the reply is what is safe; handing it to another
thread, or to a callback that outlives the call, is not. Writing to the field
materializes a copy first, so code that mutates what it received behaves the same
whether the field is annotated or not.

What the annotation is worth, measured on the same echo with a 64-byte `text` and a
64-byte `note` (`bm_idl_reply_allocations_*`):

| One generated echo, same reply size | Allocations per reply |
| --- | --- |
| The note owned | 8 |
| The note annotated `[borrowed = true]` | 4 |

Without the option the note is copied out of the frame into the handler's struct and
copied again into the message that becomes the reply; with it, the field is decoded
and encoded where it lies. Annotate the fields a handler passes straight through: a
token it echoes, an id or a name it only reads. Leave it off for a field the handler
stores, rewrites or concatenates — the first write copies anyway, so the annotation
would only move the cost.

#### Which payloads travel compressed

The frame bit is the wire contract; whether to ask for one is a separate decision, and
`compress::estimator` makes it. `worth_compressing()` reads at most
`RPC_COMPRESSION_PROBE_BYTES` (4 KiB) of the payload and answers "skip" only on evidence:
the payload starts with the header of a container that is already entropy coded (gzip,
zlib, zstd, lz4, xz, bzip2, zip, 7z, rar, png, jpeg, gif, webp, ogg, flac, matroska, mp4),
or fewer than `RPC_COMPRESSION_PROBE_REPEAT_PERCENT` (1%) of the four byte sequences in
the sample have been seen before. Text, JSON and protobuf repeat an order of magnitude
more than that; encrypted or packed bytes repeat almost never.

Every path asks it — the unary request, a stream message from the client, the unary reply,
a stream message from a handler and the asynchronous reply — and the "did the block
actually shrink" comparison stays where it was. The estimator can therefore only save a
compressor call, never send a frame larger than the plain one, and a payload it skips
travels exactly as it did before compression existed.

#### Requests without a copy

An async handler reads the bytes the socket read, not a copy of them: the dispatch
pins the payload out of the connection's read buffer (`Buffer::pin`), and the share
keeps that storage alive until the handler drops the request. The read buffer stays
the owner, and before it compacts or grows over bytes a share can name it copies its
live region into storage of its own, so a pin costs one reference count and no
memcpy. A payload that arrived compressed is expanded first and the share names the
expansion instead.

A share is read only: writing through it detaches, so a handler that mutates the
request it was handed cannot reach the connection's buffer. Streaming frames are
still copied into the stream's queue, because a worker blocks in `recv()` and holds
the bytes for as long as the stream lives.

Generated stubs plug straight in: pass
`[&channel](service, method, request) {
    return channel.call(service, method, request); }`
to the generated `<Service>Client`, and register a `<Service>Dispatcher` with
`server.register_service(std::string(Service::service_name()), ...)`. The
generated test in `tests/idl_generated_compile_test.cpp` exercises exactly that
path over a loopback socket.

## Handler exceptions and call lifecycle

A call has exactly one terminal state, and every way of reaching it shares one
settlement. That is what lets a handler be written without bookkeeping: however the
call ends — the handler answers, an interceptor refuses it, the worker queue is full,
the caller cancels it, the peer closes the socket, `shutdown(grace)` runs out of
patience or a deadline passes — the framework closes the call once. Completion hooks
run once, latency and outcome metrics are recorded once, the audit line a stream
writes is written once, the trace span is exported once, and the connection window
and limiter slots come back once.

What the peer sees differs by call shape, because only a unary call has a frame it can
answer:

| Exit | Synchronous unary | Async unary | Stream |
| --- | --- | --- | --- |
| the handler answers | one reply | one reply | one `STREAM_END` |
| admission or interceptor refusal | one reply, that status | one reply, that status | one `STREAM_END`, that status |
| worker queue or pool refusal | — (runs inline) | one `RESOURCE_EXHAUSTED` reply | one `STREAM_END` `RESOURCE_EXHAUSTED` |
| caller cancel (`STREAM_CANCEL`) | — (a cancel names a stream) | — | one `STREAM_END` `CANCELLED` |
| peer close | no frame | no frame | no frame |
| `shutdown(grace)` timeout | not tracked, so not retired; the reactor pool closes after the grace | retired as `RPC_CANCELLED`, no frame | one `STREAM_END` `RPC_CANCELLED` |
| deadline | `DEADLINE_EXCEEDED` before dispatch; a running handler is not interrupted | one `DEADLINE_EXCEEDED` reply | one `STREAM_END` `DEADLINE_EXCEEDED` |

Three rules follow from it:

1. **A stream ends itself when the handler returns; an async call does not.** A stream
   handler that returns without `finish()`/`fail()` ends the stream with `OK`, because
   there is nothing left for the peer to wait for. An async handler that returns without
   `reply()` leaves its caller waiting until its own deadline, so it must answer. In both
   shapes, once the call is over a later write is refused rather than duplicated:
   `reply()` writes nothing, and every operation on a settled stream — `recv()`, `send()`,
   `finish()` and `fail()` — answers `RPC_CANCELLED`. Settlement drops the reactor that
   settled the call, so the refusal is also what keeps a handler that outlives its call from
   waiting on, or posting into, an object its owner may already have destroyed. A gRPC
   stream keeps answering `INVALID_ARGUMENT` for a write past its own `finish()`, because
   that verdict is the transport's to make and it already knew.
2. **Hooks observe, they do not decide.** A completion hook sees the final
   `Expected<Buffer>` and must not change it. A hook that throws is logged and the
   remaining hooks still run, because a link that holds a resource — the limit link's
   slot is the reference case — must not leak it just because a neighbour is buggy.
3. **Exceptions are contained, not invited.** A handler, an interceptor link or a stream
   admission callback that throws is logged and answered `INTERNAL_ERROR` through the
   same terminal path, so the peer sees one frame instead of silence. Containing an
   exception is the framework keeping its promise; a handler that throws is still a
   defect, and the error it produces says nothing about the caller's request.

So a handler needs no `try`/`catch` around its own body to keep the call consistent, and
no flag to remember whether it already answered:

```cpp
server.register_async_service(
    "Lookup", [](tinyrpc::rpc::RpcServer::RequestContext context, tinyrpc::Buffer request) {
    // Throwing here is answered with INTERNAL_ERROR and settles once.
    if (request.size() == 0) {
        context.reply(tinyrpc::ErrorCode::INVALID_ARGUMENT);
        return;  // the call is over; a second reply would write nothing
    }
    tinyrpc::Buffer reply;
    // ... work that may block, and may throw ...
    context.reply(reply);
    });
```

A stream's deadline timer is armed when the `STREAM_START` is admitted and cancelled when
the stream settles. The request id is chosen by the peer and may be reused, so a timer
that fires for a stream which has already ended does nothing at all.

## Client connection pool

```cpp
#include <tinyrpc/tinyrpc.hpp>

tinyrpc::rpc::ConnectionPool pool("127.0.0.1", 9000);   // one pool per node
auto lease = pool.acquire();                            // Expected<ConnectionLease>
if (!lease) {
    // RESOURCE_EXHAUSTED: every channel for this node is checked out
}
auto reply = lease->call("Echo", "Echo", request.view());
// the channel returns to the pool when the lease goes out of scope
```

Each `BackendNode` owns one pool. Channels are created on demand up to
`max_connections`, parked when the lease dies, and reused while they are still
connected and inside `idle_timeout_ms`; expired or disconnected channels are
closed instead of being parked, so a broken peer never comes back from the idle
queue. A parked socket is also proved alive before it is lent: the pool waits for
readability with no timeout and peeks one byte without taking it, and an empty
answer means the peer closed while the socket sat here, so the channel is dropped
and another is taken. That peek runs outside the pool lock, and the park is given
up for a fresh dial after the second dead socket in a row. The default
`idle_timeout_ms` is `CLIENT_CONNECTION_IDLE_TIMEOUT_MS` (5 s), below both idle
deadlines this framework's own servers apply, so the peek is the exception rather
than the rule. Leases are move-only RAII handles, channel creation happens outside the
pool lock, and idle expiry is checked lazily on acquire with an injected
millisecond clock. `live_count()`, `idle_count()`, `created_count()` and
`dropped_count()` are exposed for metrics.

A `ConnectionBudget` adds an optional process wide ceiling shared by several
pools, so a client that fans out to many nodes cannot exhaust the file descriptor
budget even when every per-node cap is respected. Pools share the budget by
ownership, and every path that retires a channel hands its slot back:

```cpp
auto budget = std::make_shared<tinyrpc::rpc::ConnectionBudget>(256);
pool_a.set_budget(budget);
pool_b.set_budget(budget);                  // summed live channels stay <= 256
```

Channels a pool already holds are charged to the budget when it is attached, and
released when the pool dies, so `live_count()` never drifts from reality.
`set_budget()` returns false instead of overcommitting when the budget is too
small for what is already open.

The ceiling belongs to the process, not to a node, and that is the trade it makes.
A node's `max_connections` bounds that node; it is not a reservation out of the
ceiling, so a burst at one backend spends allowance another backend would have
used and a call to a node with idle sockets comes back `RESOURCE_EXHAUSTED`. The
alternative -- a per-node cap and nothing above it -- only meets the descriptor
limit once the caps are multiplied by every node a process talks to, which is the
failure the budget exists to prevent. Two readings say which side refused:
`ConnectionBudget::refused_count()` counts the refusals the ceiling made, and
`RpcClient::publish_metrics()` publishes
`tinyrpc_rpc_client_connection_budget_refused_total{node="..."}` per node, so a
scrape names the backend whose calls were turned away. A pool that refused on its
own `max_connections` moves neither number.

The pool a client shares between calls -- `SharedChannelPool`, the one behind `RpcClient`, whose
`acquire()` is what a facade calls per attempt -- lends a *loan* rather than a bare reference. A
`Loan` is a move-only RAII handle that reserves one of the channel's
`CLIENT_MAX_INFLIGHT_PER_CONNECTION` slots for the duration of one call, and gives the slot back
when it goes or is `reset()` early. Reserving is what makes the slot count true: a caller that
only read how many calls were already submitted saw the same idle channel as every other caller
arriving at the same moment, so a burst was promised the same slot once per caller and one of
them was then refused deeper in, after the promise. `acquire()` therefore reserves under the
pool's lock and stops at the ceiling with `RESOURCE_EXHAUSTED` instead of overcommitting, opening
another channel when `max_connections` still has room. The same reservation is why a channel with
a loan on it is never retired: it may not have dialled yet, so it looks idle, and its borrower is
the one that will hear about a peer that is gone. Drops -- and with them the return of a
`ConnectionBudget` unit -- happen only on entries no call holds, on the acquire path that sweeps
or when a draining pool is swept.

Which call takes which pool is a rule, not a knob. A unary attempt -- the synchronous `call()`
and every attempt of a `call_async()` -- borrows a loan from the shared pool, because a request
that ends with one answer needs its channel only for as long as that answer takes. A streaming
call takes a **lease** from the leased pool instead (`RpcClient::open_stream`), for the reason the
lease exists at all: a stream pins one connection for its whole life, so sharing it would make
every other call on that socket wait behind it. Every node carries both pools, built side by side
in `RpcClient::add_node` from the same `ConnectionPoolOptions` and under the same
`ConnectionBudget`.

A node that a registry delta removes is drained, not dropped. The balancer retires it so nothing
new selects it, `begin_drain()` on the shared pool turns off loans and lets go of every channel no
call is on, and a call already out keeps the channel it holds -- the pool's own reference goes
away, which is safe precisely because the borrower holds one too. A draining pool lends nothing,
so nothing else ticks for it: `RpcClient` prunes its draining pools and calls `sweep(now)` on each,
which is where the entry the last loan left behind is finally dropped, and a node's two pools are
destroyed only once both report `live_count() == 0`.

The counters describe that lifecycle. `live_count()` counts the channels the pool holds, loaned or
not, so it does not fall while calls are out and only reaches zero once the last of them is over
and a sweep has retired its entry. `busy_count()` counts the channels with at least one loan on
them, `created_count()` and `dropped_count()` count channels ever opened and ever let go,
`budget_refusals()` counts the refusals the process-wide `ConnectionBudget` made for this node --
kept apart from the ones this node's own `max_connections` made, the same split the leased pool
keeps -- and `draining()` says whether the pool will lend again.

## Client facade

`include/tinyrpc/rpc/rpc_client.hpp` composes the governance headers into one
call path, so callers do not have to re-derive the ordering or the failure
feedback loops. Which pool each attempt rides, and what happens to a node a
registry delta removes, is under
[Client connection pool](#client-connection-pool).

```cpp
#include <tinyrpc/tinyrpc.hpp>

tinyrpc::rpc::RpcClientOptions options;
options.rate_per_second = 5000.0;           // 0 disables the limiter
options.burst_capacity = 10000.0;
options.budget = budget;                    // optional process wide ceiling
tinyrpc::rpc::RpcClient client(options);
client.add_node("node-a", "10.0.0.1", 9000, 2);
client.add_node("node-b", "10.0.0.2", 9000, 1);

auto reply = client.call("Echo", "Echo", request.view());
```

Each call walks rate limiter -> load balancer -> per-node pool -> circuit breaker
-> `RpcChannel::call`, and the real outcome feeds back into the balancer and the
breaker. It fails fast with `OVERLOADED` when the bucket is dry, `CIRCUIT_OPEN`
when the breaker is open, or `NO_AVAILABLE_BACKEND` when every node is isolated.
The breaker is consulted after a lease is taken so that a half-open probe always
lands on a real attempt instead of being consumed by a call that fails early.

`options.strategy` picks the balancer and `options.zone` is the zone preference
handed to whichever one is built. A consistent-hash client places calls by the
routing key, carried as the last argument of `call()` and `open_stream()`:

```cpp
options.strategy = tinyrpc::rpc::LoadBalanceStrategy::ConsistentHash;
options.zone.local_zone = "eu-west";        // optional, works with every strategy
tinyrpc::rpc::RpcClient client(options);
client.add_node("cache-a", "10.0.0.1", 9000, 1, "eu-west");
auto reply = client.call("Cache", "Get", request.view(), 0, "tenant-42");
```

Only backend-side failures (socket, connection closed, timeout, IO error,
deadline exceeded, `OVERLOADED`, `RESOURCE_EXHAUSTED`, `INTERNAL_ERROR`) isolate
a node or move the breaker; a rejected request or a missing method does not,
because it says nothing about node health. A node with no local capacity is shed
from the balancer but does not move the shared breaker. `balancer()`,
`breaker()`, `limiter()` and `set_balancer()` expose the underlying objects for
tuning and for wiring the admin config callback.

Shedding a node and blaming it are different verdicts on the same attempt, so the
count a selection opened is closed on every way out: the call's own outcome settles
it as a success or a failure, and a refusal — an open breaker, no local capacity, a
request the peer rejected — closes the count without touching health. The facade
does that through `governance::AttemptGuard`, whose destructor closes a count nobody
settled, so a path that forgets to report cannot leave a node looking busy forever.
A balancer of your own that counts attempts owes the same: the count is what a
latency-aware strategy reads to decide load, so a leaked one misplaces every
later call.

### Declaring what a repeat means

A unary call that fails after its bytes reached the peer is ambiguous: the peer may have run the
handler and lost the answer. The facade does not guess -- `CallOptions` is how a call says what a
repeat of it would cost:

```cpp
tinyrpc::rpc::CallOptions declared;
declared.idempotency_key = key;      // exactly 16 bytes, or the call is refused
auto reply = client.call("Orders", "Create", request.view(), declared);
```

The key travels in the frame's metadata, which is what `make_idempotency_interceptor` on the
server dedups on: a repeat carrying the same key replays the first answer instead of running the
handler again. A key of any other width is refused with `INVALID_ARGUMENT` before the call spends
a bucket token, because a truncated key would make two different calls look like one -- the wire
width is `codec::RPC_METADATA_IDEMPOTENCY_KEY_SIZE` and nothing shorter is accepted.

`declared.repeatable = true` is the cheaper statement: the call carries no side effect a repeat
could duplicate. It dedups nothing, so a server without the idempotency link runs the handler on
every call; what it licenses is a repeat after the frame went out, which is otherwise exactly the
case the facade refuses. A call that declares neither is only repeatable when it provably never
left this process.

Under `call_async` the declaration means the same and survives the deferral: the key is on the
frame before the call is handed off.

### Repeating a failed attempt

The facade repeats by default. `options.retry` is the same `RetryPolicy` a retry link takes, and
one call is one trace with one span per attempt, so a call that needed three tries reads as three
hops of one request rather than as one span that hides where the time went:

```cpp
tinyrpc::rpc::RpcClientOptions options;
options.retry.max_attempts = 3;                      // counts the first try; 1 turns it off
options.retry.initial_backoff = std::chrono::milliseconds(50);
options.retry_budget = std::make_shared<tinyrpc::rpc::RetryBudget>();   // optional, see below
```

Each repeat runs the whole path again -- bucket, node choice, lease, breaker -- which is the one
thing a channel-level retry link cannot do, because selection needs the pools. Wrapped that way,
the repeat that follows a failure lands on the next node instead of the one that just failed.

The line it will not cross is whether the frame went out:

| What failed | Repeatable without a declaration |
|---|---|
| nothing was written: a dial that failed, a node with no local capacity | yes, on another node |
| the frame was written, and the peer answered with a retryable status, closed, or timed out | no -- only with `repeatable` or an idempotency key |

The first row is free: the peer cannot have run a request it never received. The second is the
caller's decision, because half of a unary failure is indistinguishable from "it ran and the answer
was lost". A repeat the facade refuses before it starts does not replace the answer the last
attempt that reached a node gave -- an open breaker after a socket error still answers the socket
error.

A refusal that came from the peer's own capacity carries a number of its own: the reply says how
long to wait, and that wait is a floor under `options.retry.initial_backoff` rather than a
replacement for it -- the longer of the two is what the facade waits. A deployment bound that
frees a slot in 200 ms is not something a fixed backoff can guess, and a caller that repeated at
its own pace would spend its attempts inside the window the answer described. A wait that does not
fit in what is left of the caller's budget ends the call instead of being shortened, for the same
reason a backoff does not fit: it would be that failure, reported later.

The caller's timeout bounds the *call*, not each attempt: an attempt gets what is left of it, so a
retry cannot make one call take three times the timeout that was asked for. That also means a
timed-out attempt leaves nothing to retry with, which is why `DEADLINE_EXCEEDED` and a full-budget
timeout end the call.

`call_async` repeats on the same terms, one step later: the first attempt is on the wire before
it returns, and the attempts it earned are made by whoever collects the future, because an
attempt cannot be repeated before it failed and waiting for that here would make an asynchronous
call block. Two consequences follow. A repeat re-reads the request, so a facade that is allowed to
repeat keeps its own copy of the request bytes for the life of the future -- which is why a caller
whose buffer goes away immediately should ask for one attempt. And a repeat on the collector's
thread is still a blocking dial, so collecting a future is work, not a no-op.

`options.retry_budget` is what a repeat is paid for with. A `RetryBudget` shared by every facade in
a process charges one token per repeat and earns a fraction back per successful call, so a client
whose calls work keeps the ability to repeat and one that is failing everywhere stops amplifying
it.

How much of that happened is a number: `client.publish_metrics(registry)` adds
`tinyrpc_rpc_client_attempts_total` -- every attempt the facade started, the first try included,
so a fronting layer that knows its own request count reads the repeat rate off it -- and
`tinyrpc_rpc_client_retry_budget_exhausted_total`, the repeats a drained budget refused. The
second is the one the answer cannot show: a call the budget stopped reads exactly like a call that
never retried. Both are published as deltas against the previous scrape. A third,
`tinyrpc_rpc_client_connection_budget_refused_total{node="..."}`, is per node: the connection
budget is one ceiling for the process and cannot say which backend it refused, so each node's
pools count what it turned away for them.

Streams take the same path rather than a parallel one:

```cpp
auto stream = client.open_stream("ChatService", "Both");   // limiter, balancer, pool, breaker
if (!stream) {
    // OVERLOADED / CIRCUIT_OPEN / NO_AVAILABLE_BACKEND, decided before anything is dialled
}
stream.value().send(first_message.view());
```

The lease lives inside the handle and the attempt that selected the node lives next
to it, which is what makes a stream's lifetime explicit: `close()` settles the
outcome once, returns the connection to its pool and spends the handle, so `valid()`
turns false and a later `send`/`recv`/`finish` answers `CONNECTION_CLOSED`. Letting
the handle die unclosed does the same work, so closing is never required for
correctness — it is required for a pool to reuse the connection before the caller
drops the handle, and a pool with one connection is the case where that is visible:
the next `open_stream` succeeds after `close()` and fails with `RESOURCE_EXHAUSTED`
before it. A stream closes once, records its span and tells the breaker and
balancer how it ended; `cancel` counts as the caller's decision and does not
isolate a node, while a socket failure does. IDL services declare their streaming
methods and the generated stubs carry them end to end:

```idl
service ChatService {
    rpc Single(Line) returns(Line);
    rpc Both(stream Line) returns(stream Line);
    rpc Upload(stream Line) returns(Line);
    rpc Feed(Line) returns(stream Line);
}
```

```cpp
generated::ChatServiceDispatcher dispatcher(implementation);
dispatcher.register_with(server);   // one call, unary and streaming methods alike
```

The four shapes map onto the three existing frame types, so the wire format did
not change for this.

## Serving gRPC streaming methods

`include/tinyrpc/rpc/grpc_bridge.hpp` serves the shapes a unary route cannot. A
streaming path is registered on the endpoint with the shape it declares, and the
handler hands the stream to `GrpcBridge::serve()`, which resolves the path to a
service and enters `RpcServer::invoke_stream` -- the same interceptor chain, the
same worker pool and the same accounting a native stream call gets:

```cpp
tinyrpc::rpc::GrpcBridge bridge(rpc_server);
bridge.attach(grpc_endpoint);                     // the unary prefix route
grpc_endpoint.route_stream(                       // one route per streaming method
    "/pkg.Chat/Both",
    [&bridge](tinyrpc::http2::GrpcStream stream) { bridge.serve(std::move(stream)); },
    tinyrpc::http2::GrpcMethodKind::Bidi);
```

The shape is declared at the route because the wire does not carry it: the frames
of a one-message call and of a thousand-message call are the same. What each
declaration makes the transport enforce:

| `GrpcMethodKind` | what is refused, and where |
| --- | --- |
| `Unary` | the call itself: a stream opened on it is answered `UNIMPLEMENTED`, and no handler runs |
| `ServerStreaming` | a second request message -- `INVALID_ARGUMENT` as the message arrives |
| `ClientStreaming` | a second answer -- `INVALID_ARGUMENT` where the handler writes it |
| `Bidi` | neither direction |

Everything else belongs to the handler. `recv()` reports `false` when the peer
half-closes instead of ending the call, `send()` frames the message so a handler
never spells a prefix, and returning without `finish()`/`fail()` ends the stream
with `OK`, exactly as a native stream handler does.

Three bounds can be hit, and all three are errors rather than stalls:
`GRPC_MESSAGE_LIMIT` per message, `GRPC_STREAM_QUEUE_BYTES` for messages the
handler has not read yet, and `GRPC_STREAM_PENDING_BYTES` for answers written
into a peer that is not reading. Inbound credit goes back to the peer when
`recv()` *takes* a message, not when it arrives, so an upload faster than the
handler reads is a window rather than a `RESOURCE_EXHAUSTED`.

A streaming call obeys the same `grpc-timeout` a unary one does. The deadline is
armed before the handler starts, `GrpcStream::deadline_ms()` exposes that instant
to a handler that would rather stop itself, and when it passes the call is
abandoned: `recv()` wakes, `send()` fails, and the trailers carry status 4. A
cancel is the same path with the peer's reason -- `RPC_CANCELLED` for a reset,
`CONNECTION_CLOSED` for a socket that went -- and the first reason to arrive is
the one a handler sees, so a reset is never relabelled by the erasure that
follows it.

`grpc.health.v1.Health/Watch` is served this way by `GrpcHealth::attach`: one
request, then one answer per status change, which is what lets a load balancer see
a service drain on a connection it already has.

Foreign clients drive all of it: `scripts/grpc_interop.sh` uses `grpcurl` for
unary and server streaming, and a `grpc-go` client for client streaming,
bidirectional echo, a reader slower than the writer, cancel and deadline. See
[grpc_interop.md](grpc_interop.md).
