# gRPC interoperability harness

The endpoint in `include/tinyrpc/http2/` is tested by a C++ client built from the same headers, so
the suite proves that the two halves of this tree agree with each other. That is not the same
claim as "a gRPC client accepts what we send", and the difference has already cost one round: the
HPACK incompatibility in #109 was found by a foreign client, not by a test. This harness is the
leg where "our client also accepts it" stops being the argument.

Four files, one fixture, no generated code:

| Path | What it is |
| --- | --- |
| `tools/grpc_interop/proto/interop.proto` | the contract the foreign clients are given |
| `tools/grpc_interop/server.cpp` | a fixture `Http2Server` that answers it, plus health and reflection |
| `tools/grpc_interop/client/main.go` | a `grpc-go` client that makes the same claims a second time |
| `scripts/grpc_interop.sh` | the harness: starts the fixture, drives every leg, checks the answer |

The fixture is built by `TINYRPC_BUILD_INTEROP=ON`, which is off by default and which refuses a
configure with `TINYRPC_ENABLE_COMPRESSION=OFF` or `TINYRPC_ENABLE_TLS=OFF`: the harness asks for
gzip and hands the fixture a certificate, and a build missing either component could only refuse
those legs — a support matrix that says "not built here" is one nobody can read as a compatibility
claim.

There is no `protoc` in the picture, on purpose. The descriptor the fixture registers with
reflection is assembled field by field in `server.cpp` (`interop_descriptor()`), so what a client
reads back is reviewable text rather than a blob that changes when a generator's version does. The
Go client does not generate stubs either: it carries a 30-line codec and hands it to
`grpc.ForceCodec`, which is the smallest thing that can still disagree with us about the wire.

## What each method proves

One method per transport fact, so a failing leg names the fact:

| Method | The one thing it is here for |
| --- | --- |
| `Echo` | bytes round trip through HPACK, the five byte prefix and the trailers |
| `Fail` | a non-OK status crosses with its code, its message and a `google.rpc.Status` detail |
| `Big` | a 300 KB answer crosses the 64 KiB default window several times, byte for byte |
| `EchoMeta` | request metadata reaches the handler, reply metadata reaches the client |
| `Sleep` | a deadline the client sets ends the call at the client, with `DEADLINE_EXCEEDED` |
| `ServerStream` | one request, three answers in order, and the call ending with `END_STREAM` |
| `ClientStream` | five request messages and a half-close, answered once with all of them in order |
| `BidiStream` | a reply for each request, written before the next one arrives |
| `Window` | sixteen 8 KiB answers to a client that reads slower than the server writes |

The four streaming methods are the half of this contract a unary table cannot express. The frames
of a one-message call and of a thousand-message call are the same, so a shape is declared twice and
never inferred: `GrpcMethodKind` where the fixture registers the route, which is what the transport
holds the handler to (`ServerStreaming` refuses a second request message, `ClientStreaming` a second
answer, `Bidi` neither), and `client_streaming`/`server_streaming` in the `MethodDescriptorProto`
the fixture builds by hand, which is what a client with no proto file reads the shape from. `Window`
is the leg with backpressure in it: the server writes past the 64 KiB window without reading again,
and the client's slow reads are what releases the credit.

`Big` is the leg that also runs compressed: grpcurl asks for gzip by default, so the second
invocation of it is the same bytes through the negotiated encoding. That second invocation is
measured rather than read: `grpc-encoding` is a transport header every client consumes, so the
bytes the answer costs on the wire -- counted by a proxy in front of the fixture -- are what tell
a compressed answer from a plain one. `Fail` is the leg that checks
the client's exit status, not only its output: a status code in the trailers that a client does not
turn into a failed call is a status the client did not read.

## The legs

`scripts/grpc_interop.sh --build-dir DIR --go-client PATH [--grpcurl PATH] [--port N]`

1. `list` -- reflection answers a real client that was given no `-proto` at all.
2. `describe` -- `file_containing_symbol` resolves `Echo` and `Sleep` to `interop.proto`. An
   endpoint that only implements the service list passes leg 1 and fails here.
3. `Echo` -- a unary call round trips its bytes.
4. `Fail` -- the call fails, the code is `NotFound`, and the message is the one the handler set.
5. `Big` -- 300000 bytes come back, and `python3` compares all of them rather than their length.
6. `Big` under gzip -- the same answer, costing far fewer bytes downstream than it carries, and
   every byte of it intact.
7. `EchoMeta` -- the header the client sent is echoed in the reply headers.
8. `ServerStream` -- `grpcurl` opens the call from the descriptor alone and collects three
   answers, in order, one JSON object per line, under a timeout: a stream whose `END_STREAM` never
   came would hang rather than fail, and a hang is not a verdict.
9. The `grpc-go` client -- `Echo`, `Fail`, `Big`, `EchoMeta`, `Health/Check` and a 300 ms deadline
   against `Sleep`, then every streaming shape: `ServerStream` in order, `ClientStream` with five
   messages, `BidiStream` turn by turn, `Window` to a reader slower than the writer, a cancel that
   ends the call as `Canceled` and leaves the connection answering, and a deadline that ends a live
   stream as `DeadlineExceeded`.
9b. The client facade against the `grpc-go` endpoint -- `Echo`, `Fail` and `Big` through
   `rpc::GrpcClient`, the one direction where this tree is the caller and every other leg's
   "the writer checks its own reflection" argument does not apply. The request is gzip-encoded and
   the reply is advertised as gzip too, so each side's compressor is read by the other
   implementation: grpc-go registers no codec of its own, and the endpoint imports one, which a
   missing import would turn into a refused call rather than a quiet identity path.
10. `grpcurl` over TLS -- the same endpoint restarted behind `--tls-cert/--tls-key`, reached with
   `-cacert` and `-authority localhost`: the handshake, ALPN `h2` and reflection in one call.
11. The same call with no trust anchor -- it must fail, because a leg that only tests the accepted
   handshake cannot tell whether the chain was checked at all.
12. `openssl s_client -alpn http/1.1` -- the handshake completes and then the endpoint says nothing.
    grpcurl can only make the "h2 is accepted" half of that claim; a client that offers nothing else
    is the other half, and the refusal has to arrive before an HTTP/2 frame is read. It arrives after
    the handshake -- RFC 9113 section 3.2 leaves a server that agreed on no protocol free to answer,
    and this endpoint declines by closing, not by an alert -- so the leg asserts two things together:
    the peer's certificate arrived (`CN = localhost`, no `ALPN protocol` line) and not one byte came
    back. The bytes are what matter: a server that sent its SETTINGS first would have spoken HTTP/2
    to a peer that never agreed to it.

The script exits non-zero on the first failure and prints what it expected. A leg never touches
the network: grpcurl is located (the CI job installs it), and the Go client is built by the caller.

## The TLS legs, and the material they use

The certificate is not the harness's own: it is the one every TLS test in this tree already uses,
`tests/tls_fixture.hpp` (CN `localhost`, SAN `DNS:localhost`, self-signed, ten years). The script
extracts the PEM into a temporary directory with the same `python3` step
`scripts/tls_example_smoke.sh` uses, so a private key never enters the tree twice and the material a
foreign client is asked to trust is the material the unit tests hand their own clients.

Two details are what make the legs mean something rather than merely pass:

- `-authority localhost`. The address the fixture prints is `127.0.0.1:PORT`, and a Go client
  ignores CN: it matches the SAN, which here is `DNS:localhost` only. `-authority` is the flag that
  sets the name both checked and sent, so the leg verifies a name instead of disabling
  verification.
- The untrusted leg is its own assertion. `grpcurl` with no `-cacert` must fail, and it must fail on
  the certificate rather than on a refused connection. Otherwise the suite would pass on an endpoint
  that wraps the socket in TLS but checks nothing.

## The bug it found

Leg 1 hung for a full minute and then reported `error reading from server: EOF`. The cause was not
in reflection: the endpoint dispatched a handler only once the caller half-closed, and a reflection
client sends one message and then waits, because the protocol lets it ask again. Every unit test
had half-closed, so every unit test passed. `Http2Server::route_after_first_message()` is the fix
-- the route is answered as soon as one whole message is in -- and
[tests/http2_server_test.cpp](../tests/http2_server_test.cpp) now pins both halves: a route that
asked to answer early answers without END_STREAM, and a route that did not still waits for it.

## The second bug it found

The TLS legs found a second one, in this tree rather than in the fixture. A `grpcurl` call over TLS
worked, and the ALPN leg then showed why that was the only thing that worked: with a peer that
offered `http/1.1` alone, the endpoint's handshake settled on *nothing* -- and the endpoint still
answered with 39 bytes of HTTP/2. `Http2Server` asserted ALPN only on the transports another
listener handed it (`adopt`); its own accept loop built the connection and queued SETTINGS without
looking. Its SETTINGS then left on the first write, which is also the call that could drive the
handshake to completion, so "not even SETTINGS" was never true for a TLS peer.

Both halves are now pinned: `Http2Server::alpn_admits()` is the one verdict, applied by the accept
loop after the handshake and by `adopt` at the door, and an h2 connection sends nothing until its
record layer knows what was negotiated. `tests/mux_tls_wiring_test.cpp` and
[tests/tls_alpn_test.cpp](../tests/tls_alpn_test.cpp) cover the two ends of the empty-handshake
case.

## Running it locally

```bash
cmake -S . -B build/gcc/interop -DTINYRPC_BUILD_INTEROP=ON
cmake --build build/gcc/interop --target tinyrpc_interop_server -j 8
go build -o /tmp/interop_client ./...
bash scripts/grpc_interop.sh --build-dir build/gcc/interop --go-client /tmp/interop_client
```

`--go-client` points at the binary, so the `go build` above runs in `tools/grpc_interop/client`.
`--port 0` (the default) asks the operating system for a port and the harness reads it back from
the fixture's first line, which is what lets several runs share a machine.

## What this leg does not cover

Client certificates are not among the legs: the fixture serves TLS with `require_client_certificate`
off, so a mutual-TLS handshake is still #150's matrix rather than a foreign client's. Streaming is
no longer a gap: all four `stream` methods above are driven here. Two of them are `grpc-go`'s alone,
because `grpcurl`'s CLI has no way to send several messages on one call -- so client streaming and
the bidirectional echo have one implementation apiece, and the legs that exercise them are
`grpc-go`'s word rather than a second opinion.

## What the client does with a stream

The client in this tree reaches these same methods, and the shape it does it in is now one path for
both cases. A stream is opened, written, ended and read as four separate verbs -- `open_stream`,
`StreamHandle::send`, `finish`, `recv` -- and a unary call is those four with one message on each
side, not a second implementation beside them. `rpc::GrpcClient` is the same four verbs one level up,
where `start` hands back a `GrpcStream` with `send`, `finish`, `recv` and `cancel`, so a caller
building its request in pieces and a caller holding one buffer end up in the same code.

Three properties of that path belong here rather than only in the header:

- **One thread drives a connection.** There is no lock inside `http2::Client`: every verb reads and
  writes the same connection, so two threads inside one client is a data race, not a queue. More
  calls than one connection carries is more connections -- `rpc::RpcClient` lends a connection to one
  call at a time, and its handover is the happens-before edge between the two threads.
- **A GOAWAY drains the connection.** Streams at or below the peer's last id still get their answers,
  streams above it fail with `Unavailable`, new ones are refused with `CONNECTION_CLOSED`, and the
  connection itself stays usable. A caller hears about the calls it lost and the ones it kept, not
  one verdict for both.
- **One message is the shape of an answer.** `StreamHandle::recv` decodes one gRPC message; a peer
  that answers with two gets `NOT_SUPPORTED` instead of a first message and a silent truncation.
  Reading a server-streamed answer message by message is not built, and this is where it would start.
- **What it advertises is what it can decode.** `http2/grpc_encoding.hpp` builds the
  `grpc-accept-encoding` table from the compressors the build carries, so the names a peer is allowed
  to answer in and the decoders that read those answers are one list rather than two that have to be
  kept in step.

## In CI

`.github/workflows/ci-linux.yml` runs the harness as its own job on `ubuntu-24.04`: it builds the
fixture with the interop switch on, installs a pinned `grpcurl` (version and archive digest are in
the job, so a release that changes shape fails there), builds the Go client with the toolchain
`go.mod` asks for, and runs the script. The job is inside `ci-linux.yml`, so `ci-required` already
depends on it. `openssl` is on the runner image, which is what the ALPN leg needs; the script says
so out loud and skips the TLS legs when it is missing, rather than claiming them.
