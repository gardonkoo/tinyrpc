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
configure with `TINYRPC_ENABLE_COMPRESSION=OFF` -- one of the legs asks for gzip, and a build that
cannot compress would pass the leg by refusing it.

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

`Big` is the leg that also runs compressed: grpcurl asks for gzip by default, so the second
invocation of it is the same bytes through the negotiated encoding. `Fail` is the leg that checks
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
6. `Big` under gzip -- the same answer through the compression grpcurl negotiated.
7. `EchoMeta` -- the header the client sent is echoed in the reply headers.
8. The `grpc-go` client -- `Echo`, `Fail`, `Big`, `EchoMeta`, `Health/Check` and a 300 ms deadline
   against `Sleep`, all from a second implementation.

The script exits non-zero on the first failure and prints what it expected. A leg never touches
the network: grpcurl is located (the CI job installs it), and the Go client is built by the caller.

## The bug it found

Leg 1 hung for a full minute and then reported `error reading from server: EOF`. The cause was not
in reflection: the endpoint dispatched a handler only once the caller half-closed, and a reflection
client sends one message and then waits, because the protocol lets it ask again. Every unit test
had half-closed, so every unit test passed. `Http2Server::route_after_first_message()` is the fix
-- the route is answered as soon as one whole message is in -- and
[tests/http2_server_test.cpp](../tests/http2_server_test.cpp) now pins both halves: a route that
asked to answer early answers without END_STREAM, and a route that did not still waits for it.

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

TLS with ALPN is not here yet: every leg is cleartext, so `grpcurl` over `h2` remains unproven by a
foreign client. Streaming is the other gap, and it is #121's: the fixture's methods are unary
because the handler signature is, and a streaming leg would test a shape this tree cannot serve.

## In CI

`.github/workflows/ci-linux.yml` runs the harness as its own job on `ubuntu-24.04`: it builds the
fixture with the interop switch on, installs a pinned `grpcurl` (version and archive digest are in
the job, so a release that changes shape fails there), builds the Go client with the toolchain
`go.mod` asks for, and runs the script. The job is inside `ci-linux.yml`, so `ci-required` already
depends on it.
