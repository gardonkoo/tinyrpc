# tinyrpc

Lightweight C++17 RPC framework. The core library has no external runtime
dependency: INI / restricted JSON / IDL parsing, the frame codec, the reactor and
the connection pools are all implemented in-house, and the non-template half of it
compiles once into `libtinyrpc.a`. `-DTINYRPC_HEADER_ONLY=ON` inlines it back into
the headers if you want the include-only build; both modes come from the same
source, and [docs/compiled_core.md](docs/compiled_core.md) says why the default
moved.

## Quick start

Build and install the library. Payload compression and TLS are enabled by default;
pass `-DTINYRPC_ENABLE_COMPRESSION=OFF` or `-DTINYRPC_ENABLE_TLS=OFF` to drop a
component, or both to get a core-only build:

```bash
cmake -S . -B build/release -DCMAKE_BUILD_TYPE=Release -DTINYRPC_BUILD_TESTS=OFF
cmake --build build/release -j
cmake --install build/release --prefix "$HOME/.local"
```

`cmake --install` writes `share/doc/tinyrpc/LICENSE` and
`share/doc/tinyrpc/THIRD_PARTY_NOTICES.md` alongside the headers, archive and
CMake package files. Installed consumers include only the public umbrella header
`<tinyrpc/tinyrpc.hpp>`. The single platform/feature support table lives in
`cmake/support_matrix.json`: Linux, Darwin, FreeBSD, NetBSD, OpenBSD, DragonFly,
SunOS, AIX, Windows and Cygwin all declare core, compression and TLS support. The
feature switches stay independent, so every combination of compression and TLS on/off
is buildable on those platforms.

Point a separate project at that prefix. `CMakeLists.txt`:

```cmake
cmake_minimum_required(VERSION 3.20)
project(quickstart LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
find_package(tinyrpc 0.9 REQUIRED)
add_executable(quickstart main.cpp)
target_link_libraries(quickstart PRIVATE tinyrpc::tinyrpc)
```

`main.cpp` starts an `RpcServer` with two reactor threads, registers an `Echo`
service, and calls it through `RpcChannel`:

```cpp
#include <tinyrpc/tinyrpc.hpp>

#include <cstdio>
#include <string_view>

int main() {
    tinyrpc::rpc::RpcServer server(2);
    if (!server.register_service(
            "Echo", [](std::string_view method, tinyrpc::BufferView request)
                        -> tinyrpc::Expected<tinyrpc::Buffer> {
                if (method != "Echo") {
                    return tinyrpc::ErrorCode::METHOD_NOT_FOUND;
                }
                tinyrpc::Buffer reply;
                reply.append(request);
                return reply;
            })) {
        return 1;
    }
    if (!server.start("127.0.0.1", 0)) {
        return 1;
    }
    server.start_background();

    tinyrpc::rpc::RpcChannel channel("127.0.0.1", server.port(), 2000);
    tinyrpc::Buffer request;
    request.append(std::string_view("hello tinyrpc"));
    auto reply = channel.call("Echo", "Echo", request.view());
    if (!reply) {
        server.stop();
        return 1;
    }
    std::printf("%s\n", reply.value().to_string().c_str());
    server.stop();
    return 0;
}
```

```bash
cmake -S . -B build -DCMAKE_PREFIX_PATH="$HOME/.local"
cmake --build build -j
./build/quickstart   # prints: hello tinyrpc
```

## Layout

```
conanfile.py            Conan 2 recipe (core, or core plus the optional components)
include/tinyrpc/        installed headers; cmake/headers.txt marks public vs internal
  tinyrpc.hpp           public umbrella header (single include entry point)
  detail/               implementation headers, included once by src/ or inlined
  constants.hpp         protocol constants and hard limits
  version.hpp           the release number, read out of here by CMake
  error_code.hpp        ErrorCode enumeration
src/                    the compiled core (config/ today, more as units move)
src/tls_*, *compressor  the optional component archives
  expected.hpp          Expected<T, E> result type (no exceptions)
  util/                 RAII helpers, buffers, bounded lock-free MPSC queue
  codec/                endian, zigzag, varint, frame codec
  config/               INI and restricted JSON parsers
  idl/                  field types, descriptors, schema, parser, code generator
  log/                  asynchronous logger (lock-free queue, batch writes)
  concurrency/          thread pool (bounded queue, soft growth, idle reclaim)
  memory/               fixed block memory pool (lock-free free list)
  governance/           backend nodes, health isolation, load balancers
  rpc/                  unary RPC server and synchronous client channel
  net/                  reactor, sockets, connections (Linux)
  timer/                hashed timing wheel for timeouts and heartbeats
tools/idlc/             IDL compiler executable (.idl -> typed C++ header)
examples/               sample configuration files read by the tests
tests/                  unit tests (gtest)
bench/                  performance benchmarks (google-benchmark)
fuzz/                   fuzz entry points, driven by honggfuzz
cmake/Dependencies.cmake pinned third-party downloads
scripts/build.sh        build helper
scripts/check_conan.sh  build the Conan package and consume it
scripts/check_vcpkg.sh  install the vcpkg overlay port and consume its components
scripts/check_package.sh        install and consume the core library
scripts/compile_cost.sh         what each public header costs to parse
scripts/check_components.sh     install and consume the compression and TLS components
scripts/check_system_deps.sh    install and consume a system-dependency build
vcpkg/                  overlay port with compression and tls features
```

## Documentation

| Document | Contents |
| --- | --- |
| [docs/design.md](docs/design.md) | Layered structure, thread model, ownership/RAII conventions, error propagation, backpressure and limits |
| [docs/public_api.md](docs/public_api.md) | Public entry point, header/namespace boundary, stability tiers, API conventions and compatibility rules |
| [docs/extensibility.md](docs/extensibility.md) | Public extension SPI contracts, gRPC/Thrift protocol-adapter boundary and integration checklist |
| [docs/codec_spec.md](docs/codec_spec.md) | Frame header layout, varint and ZigZag encoding, message limits, validation checkpoints and illegal-input handling |
| [docs/wire_protocol.md](docs/wire_protocol.md) | Native wire semantics, protocol-neutral session model, gRPC/Thrift mapping and fixture contract |
| [docs/http_protocol.md](docs/http_protocol.md) | HTTP/1.x methods, framing, chunked/trailers, redirects, HTTP/2/gRPC profile and current gap matrix |
| [docs/config_spec.md](docs/config_spec.md) | Static INI keys and HTTP dynamic config keys, defaults, ranges and read-only parameters |
| [docs/security.md](docs/security.md) | Boundary checkpoints, enforced upper bounds, DoS surface and mitigations, known gaps |
| [docs/http_admin_api.md](docs/http_admin_api.md) | Admin HTTP routes, metrics and status codes |
| [docs/multiplexing_and_interceptors.md](docs/multiplexing_and_interceptors.md) | Protocol version 1 (multiplexing, cancellation), interceptor chain, compatibility matrix |
| [docs/release_policy.md](docs/release_policy.md) | Version scheme, what a release promises, deprecation window, release checklist |
| [docs/compiled_core.md](docs/compiled_core.md) | Compiled core versus header-only, the two delivery modes, measured include cost, and the slice order for moving the rest |
| [docs/cross_platform.md](docs/cross_platform.md) | What blocks Debian/CentOS, macOS and Windows today, and the order that work lands in |
| [CHANGELOG.md](CHANGELOG.md) | What each release contains, newest first |

## Third-party dependencies

Nothing below is linked into the core library. Dependencies for optional features are
fetched or resolved only when the matching option is enabled, and every download pins
an upstream tag and SHA256 checksum. Licences and upstream links are inventoried in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

| Dependency | Version | Used by | Option | Source |
| --- | --- | --- | --- | --- |
| googletest | 1.14.0 | unit tests | `TINYRPC_BUILD_TESTS` | CMake `FetchContent` (github.com/google/googletest) |
| Google Benchmark | 1.9.0 | benchmarks | `TINYRPC_BUILD_BENCHMARK` | CMake `FetchContent` (github.com/google/benchmark) |
| honggfuzz | 2.6 | fuzz entry points | `TINYRPC_BUILD_FUZZ` | built from the pinned tag by CI (github.com/google/honggfuzz) |
| zstd | 1.5.6 | payload compression | `TINYRPC_ENABLE_COMPRESSION` | `FetchContent` or system package (facebook/zstd) |
| zlib | 1.3.1 | gzip payload compression | `TINYRPC_ENABLE_COMPRESSION` | `FetchContent` or system package (madler/zlib) |
| lz4 | 1.9.4 | lz4 payload compression | `TINYRPC_ENABLE_COMPRESSION` | `FetchContent` or system package (lz4/lz4) |
| OpenSSL | 3.5.4 | TLS backend | `TINYRPC_ENABLE_TLS` | source build or system package (openssl/openssl) |
| mbedTLS | 3.5.2 | TLS backend (3.x required) | `TINYRPC_ENABLE_TLS` | `FetchContent` or system package (Mbed-TLS/mbedtls) |
| include-what-you-use | 0.21 (clang 17) | unused-include gate | `TINYRPC_ENABLE_IWYU` | platform package manager |
| clang-format | 18 | formatting gate | CI `format` job | platform package manager |

Notes:

- googletest, Google Benchmark, zstd, zlib, lz4 and mbedTLS are downloaded through CMake
  `FetchContent`. If `github.com` is blocked, configure with
  `-DTINYRPC_DEPS_USE_MIRROR=ON` to fetch through the gitcode mirrors instead.
- `TINYRPC_DEPS_USE_SYSTEM=ON` resolves zlib, zstd, lz4, OpenSSL and mbedTLS from the
  environment instead of fetching pinned sources; this is the whole-package packager
  shape used by distro packages and the vcpkg overlay port. The Conan recipe builds and
  bundles the pinned sources by default.
- honggfuzz is the fuzz engine and is never linked by the library, tests or a consumer:
  `scripts/fuzz.sh` expects honggfuzz with its `hfuzz_cc` wrappers on `PATH`. CI builds
  tag `2.6` from source (it needs `libunwind-dev` and `binutils-dev`).
- include-what-you-use and clang-format come from the platform; the gates pin the versions
  they expect and fail loudly when the installed tool ships a different mapping set.
- Packaging tools are third-party software too: Conan 2 (`conan>=2.4,<3`) drives the recipe
  gate and vcpkg `2026.10.16` builds and consumes the overlay port; see
  [vcpkg/README.md](vcpkg/README.md) for the port details.

## Build

```bash
#Release build plus unit tests
scripts/build.sh

#Sanitizer builds.ASAN and TSAN are exclusive; UBSan instruments single
#operations rather than the address space, so it also stacks on either one.
scripts/build.sh asan
scripts/build.sh tsan
scripts/build.sh ubsan
#ASAN and UBSAN in one binary, which is the mode CI uses for both
scripts/build.sh san
#Kernels that randomise the address space aggressively break the TSAN runtime
#("unexpected memory mapping"); build and run under:
#setarch $(uname - m) - R scripts / build.sh tsan

#Benchmarks and fuzz targets
scripts/build.sh bench
scripts/build.sh fuzz

#Fuzz the entry points(honggfuzz with its wrappers has to be installed first)
scripts/fuzz.sh --toolchain gcc --seconds 60
#What the fuzz tree declares, one per line; CI builds its matrix from this
scripts/fuzz.sh --list-targets

#Header hygiene : unused includes fail the compile
scripts/build.sh iwyu
```

`iwyu` configures the build with `-DTINYRPC_ENABLE_IWYU=ON`, which puts
[include-what-you-use](https://github.com/include-what-you-use/include-what-you-use)
in front of the compiler for every target of this project (fetched dependencies
are not analysed). The launcher in
[scripts/iwyu_check.sh](scripts/iwyu_check.sh) runs IWYU over the same flags,
prints its report, and **fails the compile** when the source includes a header
it never uses; link steps and suggestions to *add* a header pass through, since
the compiler already enforces that a symbol must be reachable. Only source files
are judged: a header's includes are checked through the sources that use them.
The pass roughly doubles compile time, which is why it is off by default.

The tool comes from the platform, so the configure step never downloads it:
install it once, next to a clang whose headers IWYU can parse against, and CMake
finds both. The gate needs the `0.21` line (clang 17): that is the release whose
gcc mapping set the launcher passes, and a different one is refused rather than
judged by another rule book.

```bash
sudo apt install iwyu clang                  # Debian / Ubuntu
sudo dnf install include-what-you-use clang  # Fedora
sudo pacman -S include-what-you-use clang    # Arch
brew install include-what-you-use llvm       # macOS
cmake -S . -B build/gcc/iwyu -DTINYRPC_ENABLE_IWYU=ON
```

Configure fails when the tool is missing, when its mapping set is not the one
this gate expects, or when no clang resource directory with `stddef.h` can be
found (IWYU parses with clang; `clang -print-resource-dir` is asked first, and
`TINYRPC_IWYU_RESOURCE_DIR` overrides it). `IWYU_BIN` and
`-DTINYRPC_IWYU_EXE=` point at a private prefix when the tool is not on `PATH`.

Straight CMake usage:

```bash
cmake -S . -B build/gcc/release -DCMAKE_BUILD_TYPE=Release -DTINYRPC_BUILD_TESTS=ON
cmake --build build/gcc/release -j
ctest --test-dir build/gcc/release --output-on-failure
```

The public headers are consumed by including them, so what they have to compile under
is your compiler, not ours: both GCC and Clang have to accept every header, alone and
under both delivery modes. One configure builds with
one compiler, `TINYRPC_CXX_COMPILER` names it (`gcc`, `clang`, or a path) and
`TINYRPC_TOOLCHAIN` reports the name it derived, which is also the directory
`scripts/build.sh` uses:

```bash
bash scripts/build.sh --toolchain clang asan   # build/clang/asan
bash scripts/build.sh --toolchain gcc ubsan    # build/gcc/ubsan
```

CI runs `release`, `san` (ASAN and UBSAN in one binary) and `tsan` under both
compilers, and fuzzes the entry points under both as well: the engine drives an
ordinary executable, so there is nothing compiler specific left in that gate. Every
mode runs its cases in parallel, because the suite is one binary per test file over
servers that all bind port 0.

Consuming code links one target, in a source build or from an installed package:

```cmake
add_subdirectory(tinyrpc)                 # or find_package(tinyrpc 0.1 REQUIRED)
target_link_libraries(your_target PRIVATE tinyrpc::tinyrpc)
```

A header-only build of the whole tree is `-DTINYRPC_HEADER_ONLY=ON`; the switch is
build-wide, and CI builds it on every pull request from two translation units so a
body that lost its `inline` fails there rather than in your tree.

## Benchmarks

`scripts/build.sh bench` builds and runs two google-benchmark executables:

- `tinyrpc_bench` — codec primitives (varint, frame encode/decode).
- `tinyrpc_rpc_bench` — end to end unary RPC over a loopback socket: a real
  `RpcServer` on its own reactor thread, a real `RpcChannel` (and a
  `ConnectionPool` variant) on the calling thread, real request/response frames.

```bash
cmake -S . -B build/gcc/bench -DCMAKE_BUILD_TYPE=Release -DTINYRPC_BUILD_BENCHMARK=ON
cmake --build build/gcc/bench -j
./build/gcc/bench/bench/tinyrpc_rpc_bench --benchmark_min_time=0.1s
```

The RPC benchmark covers three axes:

| Benchmark | Axis | Arguments |
| --- | --- | --- |
| `bm_unary_echo` | payload size vs QPS | 16 B, 256 B, 4 KiB, 64 KiB, 512 KiB, 1 MiB |
| `bm_unary_echo_pooled` | pool acquire/release overhead | 256 B, 4 KiB, 64 KiB |
| `bm_unary_echo_concurrent` | connection count | 1, 2, 4, 8 threads, 256 B payload |
| `bm_unary_echo_reactor_pool` | server reactors (round-robin dispatch) | 1, 2, 4, 8 reactors, 4 clients |
| `bm_unary_echo_pipelined` | in-flight depth vs aggregate QPS | depth 1..1024, 1..16 clients, 1..8 reactors |

`qps` is measured as calls divided by the wall clock time of the loop itself
(the concurrent case sums the per-thread rates), `us_per_call` is its reciprocal
for single threaded cases, and `bytes_per_second` counts request plus response
payload. Numbers are loopback results on the build machine, collected as a
baseline rather than a hard target; every iteration includes two syscall
wakeups (client read, server read), so absolute QPS depends on the box.

Both sides set `TCP_NODELAY`, so a synchronous call costs exactly one loopback
round trip and the ceiling is two syscall wakeups per call. Pipelining removes
that ceiling: with `depth` requests in flight per connection the reactor keeps
decoding while other answers are still on the wire, so aggregate QPS grows with
depth until the server cores saturate.

The `benchmark` job in CI (ubuntu-24.04, 4 vCPU at 2600 MHz, CPU scaling
enabled, 0.2 s per case, median of three repetitions) runs
`scripts/bench_gate.py run --summary "$GITHUB_STEP_SUMMARY"`. The summary is a
Markdown table with the columns `Benchmark | CPU time | Real time | QPS`; the
same table is printed in the job log, and the machine-readable report is
published as the `benchmark-report` artifact. Rows without a request rate (the
codec primitives) show `-` in the QPS column.

The numbers below are a snapshot of that job.

Codec primitives, no socket involved:

| Benchmark | Time | bytes_per_second |
| --- | --- | --- |
| `bm_varint_encode` | 2.17 ns | 2.15Gi/s |
| `bm_varint_decode` | 1.80 ns | 2.58Gi/s |
| `bm_frame_encode` | 6.92 ns | 40.1Gi/s |
| `bm_frame_decode` | 21.9 ns | 12.7Gi/s |

Synchronous unary echo, one call in flight per connection:

| Benchmark | QPS | us_per_call |
| --- | --- | --- |
| `bm_unary_echo/16 B` | 41.5k | 24.1 |
| `bm_unary_echo/256 B` | 27.2k | 36.7 |
| `bm_unary_echo/4 KiB` | 37.9k | 26.4 |
| `bm_unary_echo/64 KiB` | 16.8k | 59.6 |
| `bm_unary_echo/512 KiB` | 3.39k | 295 |
| `bm_unary_echo/1 MiB` | 1.26k | 794 |
| `bm_unary_echo_pooled/256 B` | 32.4k | 30.9 |
| `bm_unary_echo_pooled/4 KiB` | 38.1k | 26.2 |
| `bm_unary_echo_pooled/64 KiB` | 17.1k | 58.6 |

More client threads and more reactor threads, still one request in flight per
connection — this is the ceiling for a request/response caller:

| Benchmark | QPS | Notes |
| --- | --- | --- |
| `bm_unary_echo_concurrent/1 thread` | 32.3k | |
| `bm_unary_echo_concurrent/2 threads` | 66.3k | |
| `bm_unary_echo_concurrent/4 threads` | 120.0k | |
| `bm_unary_echo_concurrent/8 threads` | 120.1k | |
| `bm_unary_echo_reactor_pool/1 reactor` | 121k | 4 clients |
| `bm_unary_echo_reactor_pool/2 reactors` | 132k | 4 clients |
| `bm_unary_echo_reactor_pool/4 reactors` | 211k | 4 clients |
| `bm_unary_echo_reactor_pool/8 reactors` | 345k | 4 clients |

Pipelined echo — the number worth quoting. Depth is per connection, QPS is the
sum over all clients, payload is 256 B unless noted:

| Depth | Reactors | Clients | QPS | Payload |
| --- | --- | --- | --- | --- |
| 1 | 1 | 1 | 33.2k | 256 B |
| 8 | 1 | 1 | 269k | 256 B |
| 32 | 1 | 1 | 847k | 256 B |
| 128 | 1 | 1 | 2.00M | 256 B |
| 512 | 1 | 1 | 3.64M | 256 B |
| 1024 | 1 | 1 | 4.56M | 256 B |
| 512 | 4 | 4 | 8.93M | 1 KiB |
| 128 | 8 | 4 | 11.6M | 1 KiB |
| 512 | 8 | 8 | 11.0M | 1 KiB |
| 1024 | 8 | 16 | 10.8M | 4 KiB |

The peak of 11.6M requests/s comes from eight reactor threads and four client
threads on four vCPUs: 512 requests in flight per client keeps the server busy
without starving it. Sixteen client threads at 4 KiB still reach 10.8M, so
throughput is bounded by in-flight depth and cores rather than by connections —
but every one of these rows includes the loopback client's own cost, since it
runs on the same four cores.

Two caveats. CPU scaling is enabled on the runner, so absolute values move by a
few percent between runs. And 256 B comes out slower than 4 KiB in the
synchronous table: with a single request in flight the cost is dominated by the
two scheduler wakeups rather than by bytes copied, so that pair is a noise
artifact of the runner, not a payload effect — read the synchronous rows as
±10 %.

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
the base name of `--output`, or an explicit `--include`). The client header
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

## Thread pool

```cpp
#include <tinyrpc/tinyrpc.hpp>

tinyrpc::ThreadPool pool;                       // 2..64 workers, bounded queue
pool.start();
const auto queued = pool.submit([] { /* business work */ });
if (!queued.has_value()) {
    // THREAD_POOL_NOT_RUNNING or RESOURCE_EXHAUSTED: shed load, never block IO
}
pool.stop();                                    // drains accepted tasks
```

`submit()` never blocks: the task queue is a bounded lock-free MPSC ring, and a
full queue fails fast with `RESOURCE_EXHAUSTED` so reactor threads are not
stalled by slow consumers. The pool keeps `min_workers` threads, grows one at a
time when the backlog is at least twice the worker count (up to `max_workers`),
and retires surplus workers after `idle_timeout_ms` without work. Exceptions
thrown by a task are counted in `failed_count()` and do not kill the worker.
`submit()` before `start()` or after `stop()` returns `THREAD_POOL_NOT_RUNNING`.
Submitting concurrently with `stop()` is not supported: `stop()` drains only the
tasks accepted while it was running.

## Memory pool

```cpp
#include <tinyrpc/tinyrpc.hpp>

tinyrpc::MemoryPool pool;                       // 1024 preallocated, 65536 cap
auto block = pool.acquire();                    // Expected<MemoryBlock>
if (!block.has_value()) {
    // RESOURCE_EXHAUSTED: every block is checked out and the cap is reached
}
block->data()[0] = 0x42;
const tinyrpc::BufferView view = block->view();
// MemoryBlock returns the block on scope exit; release() returns it early.
```

Blocks are fixed at `MEMORY_POOL_BLOCK_SIZE` (4 KiB) and handed out from groups
of `MEMORY_POOL_BLOCK_GROUP_SIZE` blocks, so the free list only carries a compact
index. The index list is a Treiber stack with a tagged head counter against ABA;
each block keeps a magic marker, so a double release is rejected with
`MEMORY_POOL_INVALID_BLOCK` and counted in `invalid_release_count()` instead of
corrupting the list. Groups are preallocated and appended on demand under a short
mutex until `max_blocks`; beyond that `acquire()` fails fast rather than growing
without bound. Payloads larger than one block must not use the pool.

## Reactor

```cpp
#include <tinyrpc/tinyrpc.hpp>

tinyrpc::DefaultReactor reactor;
reactor.open();
auto listener = tinyrpc::create_tcp_listener("127.0.0.1", 9000);
reactor.add(listener->get(), &handler, tinyrpc::EventMask::READABLE | tinyrpc::EventMask::EDGE);
reactor.run();                                  // blocks until reactor.stop()
```

The reactor is edge triggered and single threaded: one instance per IO thread,
`add()` / `modify()` / `remove()` stay on that thread, and only `stop()` may be
called from elsewhere. `DefaultReactor` is `EpollReactor` on Linux,
`KqueueReactor` on macOS and BSD, and `PollReactor` on other POSIX Unix systems.
A callback returns `false` to have the reactor unregister
the descriptor; the handler stays owned by its caller. Reactor errors and hang-ups
route to `handle_error()`, and writable readiness is delivered before readable
readiness for the same event.

`include/tinyrpc/net/socket.hpp` wraps the syscalls the reactor needs: non-blocking
listener creation with `SO_REUSEADDR`, `accept_socket()` with `TCP_NODELAY`, bounded
`connect_tcp()`, `bound_port()` for ephemeral ports, and a `read_available()`
drain helper. The socket helpers are POSIX; Linux selects epoll, macOS and BSD
select kqueue, and other POSIX systems use `poll()`.

## Connections

```cpp
#include <tinyrpc/tinyrpc.hpp>

tinyrpc::DefaultReactor reactor;
reactor.open();
tinyrpc::ConnectionManager manager(reactor, [](tinyrpc::Connection& connection,
                                               const tinyrpc::codec::Frame& frame) {
    tinyrpc::codec::FrameHeader reply;
    reply.type = tinyrpc::codec::MessageType::UNARY_RESPONSE;
    reply.request_id = frame.header.request_id;
    return connection.send_frame(reply, frame.service_name, frame.method_name, frame.payload)
        .has_value();
});
manager.start("127.0.0.1", 9000);
reactor.run();                                  // blocks until reactor.stop()
```

`Connection` drains the socket, decodes frames incrementally, keeps incomplete
tails buffered, and hands each complete frame to the callback. A malformed frame
header, an oversized frame announcement or a recv error closes the connection
instead of desynchronizing the stream. Writes are attempted inline and only fall
back to `EPOLLOUT` when the socket buffer is full; the write backlog is capped.

`ConnectionManager` owns the listener and the accepted connections and drives
all time based work from a `TimerWheel`. Every connection receives its own idle
deadline, and peers that closed themselves are reaped by a periodic wheel timer;
a single low frequency timerfd only advances the wheel, so no per tick table
scan happens. The manager enforces `max_connections` (extra peers are accepted
and immediately closed) and exposes atomic counters for accepted, rejected and
idle-closed connections. An idle deadline is lazy: a connection that was active
when its deadline fired is simply rescheduled for the remaining time. Lifecycle
events (listening endpoint, rejected peers, idle evictions) are written through
the async logger.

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
payload. Timeouts, malformed frames and peer closes drop the connection so the
next call reconnects. Both ends are single threaded; run the reactor on its own
thread when a caller also uses a channel in the same process.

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

The block is a few TLVs in front of the routing names, so a frame without one is
byte for byte the version 1 shape, and a version 1 server never sees the flag:
the channel only sets it once the negotiated version reaches 2. On the server the
metadata drives deadline enforcement: a request already past its deadline is
answered `DEADLINE_EXCEEDED` without being dispatched, and an async handler that
is still running when the deadline passes is cut off by a timer that answers
through the same reply-once gate, so the caller stops waiting and the connection
window slot comes back. Async handlers read the trace ids through
`RequestContext::metadata()`.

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
its own deadline, so every handler must answer.

The pool is sized exactly to `worker_count` (`min_workers == max_workers`); its
queue capacity and idle timeout come from `Options::workers`
(`ThreadPool::Options`). A full queue answers `OVERLOADED` instead of blocking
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
`OVERLOADED`. A service can be given its own pool instead:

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

#### Replies without a second buffer

`register_in_place_service` (and the generated `dispatch_into` /
`register_in_place_with`) gives the handler a `Buffer&` to encode into. With no
interceptor attached that buffer belongs to the connection and keeps its
capacity between requests, so a steady reply stream allocates once per connection
instead of once per request; `send_reply` takes a view, so the storage is not
handed away. With an interceptor chain the buffer belongs to the chain instead,
because a link may replace the payload that reaches the peer.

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
queue. Leases are move-only RAII handles, channel creation happens outside the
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

## Client facade

`include/tinyrpc/rpc/rpc_client.hpp` composes the governance headers into one
call path, so callers do not have to re-derive the ordering or the failure
feedback loops:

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

Streams take the same path rather than a parallel one:

```cpp
auto stream = client.open_stream("ChatService", "Both");   // limiter, balancer, pool, breaker
if (!stream) {
    // OVERLOADED / CIRCUIT_OPEN / NO_AVAILABLE_BACKEND, decided before anything is dialled
}
stream.value().send(first_message.view());
```

The lease lives inside the handle, so the connection is held for as long as the
stream is open and goes back to its pool when the handle is destroyed. A stream
closes once, records its span and tells the breaker and balancer how it ended;
`cancel` counts as the caller's decision and does not isolate a node, while a
socket failure does. IDL services declare their streaming methods and the
generated stubs carry them end to end:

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
sample covering the server, thread pool, memory pool and log settings.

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
buffer never released is invisible in one pass. It runs nightly rather than per change; the
job prints the growth table and keeps every sample as an artifact.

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
    // OVERLOADED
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

`make_retry_interceptor` repeats only `OVERLOADED`, `CONNECTION_CLOSED` and
`CONNECTION_TIMEOUT`, only up to `RetryPolicy::max_attempts`, and only for a call that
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

## Timers

```cpp
#include <tinyrpc/tinyrpc.hpp>

tinyrpc::TimerWheel wheel;                      // 512 slots x 100 ms
const std::uint64_t id = wheel.schedule(3000, [] { /* deadline hit */ });
wheel.cancel(id);                               // no-op once fired
wheel.advance(now_ms);                          // from one reactor tick
```

The wheel is driven by an explicit monotonic millisecond clock, so tests and the
reactor share the same code path. Delays longer than one round (`slots * tick`)
survive in their slot and fire on a later round, and a clock jump of a full round
scans every slot so nothing is stranded. Callbacks run after their slot is
detached, which makes scheduling and cancelling timers from inside a callback
safe.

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
encryption: pass a TLS context, or set `allow_plaintext_remote` and accept the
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
admin_options.tls = tinyrpc::tls::make_context(server_settings).value();
tinyrpc::http::AdminServer admin(reactor, registry, admin_options);
```

With a TLS context the admin plane speaks the record layer through the same
transport seam the RPC server uses, so plaintext on that port is refused at the
handshake and a probe has to speak TLS too.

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

`AdminServerOptions::auth_token` still works and becomes one identity named
`default` with the `admin` role, so a single-secret deployment reads exactly as it
did. Setting both it and `identities` makes `start()` refuse: one of them would
silently win, and the losing secret would keep working in the operator's head
after it stopped working on the wire.

A rotation is two calls, and never a restart:

```cpp
std::vector<tinyrpc::http::AdminIdentity> table = admin.identities();
table[0].tokens.push_back(new_read_token);   // 1. add, old and new both answer
admin.set_identities(table);
// ... move the clients over ...
table[0].tokens = {new_read_token};          // 2. drop the retired secret
admin.set_identities(table);
```

`set_identities` validates before it publishes: a table with a nameless identity,
an identity with no token, a duplicate name or -- the one that matters -- a token
shared by two identities is rejected with `INVALID_ARGUMENT` and the previous
table keeps serving. `GET /admin/status` lists the names and roles in force and
never the secrets, and an audit record names the identity that acted instead of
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

- Methods: `GET` and `POST`. A POST body writes `Content-Length`
  automatically; an optional `Content-Type` can be supplied.
- Headers: caller supplied entries are sent with the request; a custom
  `Host`, `User-Agent` or `Connection` entry overrides the matching default.
- Response: the status line, headers and the body are parsed into
  `HttpResponseMessage` (`status`, `reason_phrase`, `headers`, `body`), with a
  case-insensitive `header(name)` accessor.
- Framing: `Content-Length` and `Transfer-Encoding: chunked` are both decoded,
  chunk extensions are tolerated and the trailer section is discarded. A
  `204`/`304` answer carries no body by definition.
- A transfer coding other than `chunked`/`identity` (for example
  `gzip, chunked`) is refused with `HTTP_PROTOCOL_UNSUPPORTED`: decoding it is
  the caller's job, not the framing layer's.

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

A fourth constructor argument takes a `std::shared_ptr<tls::Context>`; when it
is non-null the dialled socket is wrapped in a `TlsTransport` and the handshake
runs inside the first write. The HTTP code above the transport is unchanged,
so chunked framing, keep-alive and status handling behave identically over
plaintext and over the record layer.

```cpp
tinyrpc::http::HttpClient client("gateway.internal", 443, HttpClientOptions{}, tls_context);
```

The RPC path takes the same factory rather than a context, so the channel keeps
knowing nothing about certificates: `RpcChannel::set_transport_factory` on the
client and `ConnectionManager::Options::transport_factory` on the server both
accept `tinyrpc::tls::make_transport_factory(context)`. Server and client TLS are
the same code path. `TINYRPC_ENABLE_TLS` is on by default and builds both the
OpenSSL and mbedTLS adapters; `TINYRPC_TLS_PROVIDER` selects the runtime provider
(`openssl` by default) instead of a build-time backend switch.

```cpp
tinyrpc::net::ConnectionManager::Options connections;
connections.transport_factory = tinyrpc::tls::make_transport_factory(server_context);
```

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
| `HTTP_PROTOCOL_UNSUPPORTED` | unknown transfer coding, or a `101` upgrade answer |
| `HTTP_PARTIAL_RESPONSE` | peer closed before the declared body arrived |
| `HTTP_MALFORMED_RESPONSE` | status line, headers, `Content-Length` or chunk framing invalid |
| `IO_ERROR` / `SOCKET_IO_ERROR` | other socket or OS failure |

### Not supported

- HTTP/1.1 upgrades: a `101 Switching Protocols` answer is refused with
  `HTTP_PROTOCOL_UNSUPPORTED`; the client has no handshake to continue with.
- Streaming request bodies and response bodies with no known framing: the
  response still has to be complete before it is handed back.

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
  the mapping from `ErrorCode` to one of them, and the `grpc-status` /
  `grpc-message` trailer pair.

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
the peer's `SETTINGS_MAX_FRAME_SIZE`. A header list is bounded by
`HTTP2_MAX_HEADER_LIST_SIZE` after decoding rather than before -- the peer
picks the compression ratio, so only the expanded size means anything.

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

The frames are held to RFC 7540 rather than to what a cooperative peer sends.
Client stream ids must be odd and increase; a second HEADERS, a DATA or a
WINDOW_UPDATE on an idle stream is `PROTOCOL_ERROR`; DATA after the peer's
END_STREAM is a `STREAM_CLOSED` reset; and the request header list goes through
`http2/headers.hpp`, which rejects a field name with an uppercase byte, a
duplicate pseudo header, a pseudo header after a regular one, a connection
specific header, and a `te` other than `trailers`. A malformed request is a
protocol error rather than a `400`, because its sender is not a client that can
read a status line.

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
- Reflection. A `grpcurl` that is asked for a method list needs the descriptor
  set; the IDL compiler has the information, the wiring is not there yet.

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
whose first bytes are already read, and `feed()` pushes those bytes into the
parser. That is the whole seam -- the mux reads four bytes, hands them back to
whichever server owns the connection, and gets out of the way.

ALPN had to become visible first. `tls::Session::negotiated_alpn()` reports what
the handshake agreed on and `Transport::negotiated_protocol()` reports it for a
connection. The unreleased TLS provider ABI remains a single-schema version 1
with `negotiated_alpn` included; the loader requires exact `abi_version`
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
Trailers-Only reply alike. `use_tls(context)` puts it behind a handshake and
`negotiated_protocol()` says what ALPN agreed on. Two limits are deliberate:
calls are made one at a time rather than multiplexed onto the connection, and
there is no streaming -- both are the server side's gaps as well, and a client
that pretended otherwise would only move them. A reply larger than
`ClientOptions::max_message_size` fails the call with `LIMIT_EXCEEDED` instead of
growing the buffer.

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
answers `UNIMPLEMENTED` for async and stream-only services rather than blocking
the reactor; that is a contract, not a fallback.

## Graceful shutdown

`RpcServer::shutdown(grace)` marks the server as draining, waits up to `grace`
for requests that are already inside a handler to finish and write their
response, then stops the reactor pool and joins its threads. Requests arriving
while draining are answered with `OVERLOADED` instead of being dropped. The call
is idempotent.

```cpp
server.start("0.0.0.0", 9000);
server.start_background();
// ... serve ...
server.shutdown(std::chrono::seconds(5));
```

`HttpServer::drain(grace)` and `AdminServer::drain(grace)` do the same for the
admin plane: stop taking new work, wait for responses that are already being
written and answer late requests with `503`. The HTTP server never owns its
reactor: `stop()` unregisters descriptors and frees connections, so it must run
on the reactor thread or after the event loop exits, never while the loop is
still dispatching the same connections.

Two caveats worth knowing:

- A synchronous handler that outlives the grace window is logged
  (`graceful shutdown timed out with N request(s) in flight`) and still delays
  the join, because nothing can interrupt it: it owns the thread it started on,
  reactor or worker.
- The reactor now arms its running flag in `open()`, so a `stop()` that races the
  `run()` thread's start can no longer be lost. That race used to leave a
  reactor parked in `epoll_wait()` forever, which is what made test runs
  intermittently hang.

## Implemented so far

- Build system with all project options (tests, benchmark, fuzz, idlc,
  ASAN/TSAN, Werror, debug symbols, log disable).
- `ErrorCode`, `Expected<T, ErrorCode>`, `BufferView`, `Buffer`, `FdGuard`.
- Codec primitives: little endian load/store, ZigZag, Varint with bounded
  decoding, length prefixed strings, RPC frame encode/decode with hard size
  limits, and streaming frames (`STREAM_START` / `STREAM_MESSAGE` /
  `STREAM_END`) whose shape is checked per type.
- Message codec (`include/tinyrpc/idl`): descriptor driven encoding and decoding
  for `bool`, `int32`, `int64`, `uint32`, `uint64`, `sint32`, `sint64`,
  `fixed32`, `fixed64`, `sfixed32`, `sfixed64`, `float`, `double`, `string`,
  `bytes`, `enum` and nested messages; `optional` / `required` / `repeated`
  labels; packed and unpacked repeated fields; `map<K,V>` entries (repeated
  entry messages, key deduplication with last-wins) and `oneof` mutual
  exclusion; unknown field skipping; limits on nesting depth, repeated element
  count, map entry count and string size.
- IDL parser (`include/tinyrpc/idl/parser.hpp`, `include/tinyrpc/idl/loader.hpp`):
  hand written lexer and recursive descent parser for `package` / `message` /
  `enum` / `service`, `map<K, V>` fields and `oneof` blocks, `//` and `/* */`
  comments, `[packed = true]` field options, `stream` request and response
  markers on service methods, `reserved` field numbers, spans and names, and
  `import "file.idl"` resolved relative to the importing document; two phase
  descriptor construction with duplicate, unknown type, invalid map key type,
  field number and reserved tag validation; failures surface as `IDL_*` error
  codes and clear the schema.
- Async logger (`include/tinyrpc/log/logger.hpp`): bounded multi-producer
  lock-free queue with per-slot sequence numbers, one writer thread draining
  batches, producer-side formatting (`YYYY-MM-DD HH:MM:SS.mmm [LEVEL] tid=...
  file:line message`), atomic hot-swappable level, file sink with size based
  rotation or stderr, blocking back pressure when the queue is full, `flush()`
  barrier, and a synchronous fallback outside the running window.
  `TINYRPC_LOG_DISABLE` compiles every macro to a no-op.
- Reusable bounded MPSC queue (`include/tinyrpc/util/internal/mpsc_queue.hpp`): per-slot
  sequence numbers, CAS producers, single consumer, capacity rounded up to a
  power of two, shared by the logger and the thread pool.
- Thread pool (`include/tinyrpc/concurrency/thread_pool.hpp`): fixed worker
  floor, soft growth under backlog, hard worker cap, full-queue fast failure
  with `RESOURCE_EXHAUSTED`, idle timeout reclamation, drained `stop()`, and
  metrics for pending, completed, rejected and failed tasks. Exceptions are
  contained per task.
- Memory pool (`include/tinyrpc/memory/memory_pool.hpp`): fixed 4 KiB blocks in
  published groups, lock-free tagged Treiber free list, magic marker per block
  that rejects double releases with `MEMORY_POOL_INVALID_BLOCK`, preallocation
  plus on-demand growth up to a global block cap, and `MemoryBlock` RAII handles
  that return the block on scope exit.
- Reactor (`include/tinyrpc/net/internal/epoll_reactor.hpp`,
  `include/tinyrpc/net/internal/kqueue_reactor.hpp`): edge triggered `epoll_wait()` /
  `kevent()` loops, `eventfd` or self-pipe wakeup for `stop()`, native periodic
  timers (`timerfd` / `EVFILT_TIMER`), handler registration, callbacks that return
  `false` to unregister, and error and hangup routing. Socket helpers cover listener
  setup, `accept_socket()`, bounded connect and `read_available()` draining.
- Connection layer (`include/tinyrpc/net/connection.hpp`,
  `connection_manager.hpp`): incremental frame decoding per connection, bounded
  read and write buffers, inline writes with `EPOLLOUT` fallback, protocol errors
  closing the stream, connection cap, timer wheel driven per-connection idle
  deadlines and closed-peer reaping, and atomic accepted / rejected / idle-closed
  counters. Lifecycle events are logged.
- Transport seam and TLS (`include/tinyrpc/net/transport.hpp`,
  `include/tinyrpc/net/tls`): `Connection` reads and writes through one
  `Transport`, so a plain socket and a TLS session differ only in the factory;
  `TINYRPC_ENABLE_TLS` (on by default; OFF links neither library) builds both the
  OpenSSL and mbedTLS adapters through `net/tls/internal/provider_abi.h` and selects
  one at runtime with `TINYRPC_TLS_PROVIDER`; `verify_peer`,
  `require_client_certificate` and `peer_identity()` are available, and
  `tls::make_transport_factory` serves the RPC channel, the RPC server, the HTTP
  client and the admin plane. No header outside `net/tls/` names either library.
- Timing wheel (`include/tinyrpc/timer/timer_wheel.hpp`): hashed wheel with an
  explicit millisecond clock, carry-over for delays spanning multiple rounds,
  full-round scan on large clock jumps, cancellation, callback driven
  rescheduling, and scheduled / fired / cancelled counters. The connection
  manager uses it for idle deadlines and periodic reaping; `clear()` drops all
  pending timers on shutdown.
- INI configuration (`include/tinyrpc/config/ini.hpp`): bounded parser for
  sections and key/value pairs, typed `get_int` / `get_double` / `get_bool`
  accessors, tolerant
  comment, blank line, CRLF and whitespace handling, plus hard limits on file
  size, line length, section count and keys per section.
- Restricted JSON (`include/tinyrpc/config/json.hpp`): hand-written recursive
  descent parser for the admin configuration subset, full string escape and
  surrogate pair handling, bounded document size, depth, string length, array
  and object sizes, and typed accessors that report `CONFIG_TYPE_MISMATCH`.
- Client load balancing (`include/tinyrpc/governance/load_balancer.hpp`):
  backend nodes with consecutive-failure isolation and timed recovery probes,
  `NO_AVAILABLE_BACKEND` when nothing is healthy, and round robin, random and
  smooth weighted round robin strategies under a node count cap.
- Circuit breaker (`include/tinyrpc/governance/circuit_breaker.hpp`): closed /
  open / half-open state machine with a single half-open probe, compare-exchange
  transitions, configurable failure threshold and open window, and rejection /
  open / close counters.
- Rate limiting (`include/tinyrpc/governance/rate_limiter.hpp`): token bucket
  that starts full, refills from an explicit millisecond clock, clamps at the
  burst capacity, supports fractional costs and counts rejections.
- `idlc` code generator (`include/tinyrpc/idl/internal/generator.hpp`, `tools/idlc`):
  emits typed structs and `enum class` declarations, including `std::map`
  containers for map fields and `std::optional` members for oneof groups;
  resolves message nesting in dependency order, generates `to_message` /
  `from_message` / `encode` / `decode` helpers over the dynamic message API, and
  splits services into a client stub header (`<Service>Client` over an injected
  call callback) and a server header (`<Service>` interface plus
  `<Service>Dispatcher`).
- Unary RPC (`include/tinyrpc/rpc/rpc_server.hpp`,
  `rpc_channel.hpp`): service registry with duplicate and limit checks, frame
  dispatch with `RpcStatus` mapping and request id echo, request / failure /
  connection counters, plus a synchronous client channel with connect, request
  and response deadlines, status translation and reconnect on failure.
- Streaming RPC (`include/tinyrpc/rpc/rpc_server.hpp`,
  `rpc_channel.hpp`): `register_stream_service` on the server and
  `open_stream` on the channel, a `ServerStream` / `Stream` handle on each side
  with blocking `recv`, `send`, `finish`, `fail` and `cancel`, half close in
  either direction, per connection and per stream byte caps, a bounded receive
  queue, a deadline timer, and cancellation that wakes a handler parked in
  `recv`. `register_mixed_service` hosts a service that both answers and
  streams, so one service name keeps one entry; the generated stubs bind it
  through `register_with`, and `RpcClient::open_stream` opens one on the facade
  path, so a stream takes a rate limiter token once, selects a node through the
  balancer, holds a pool lease for its lifetime, and reports its outcome back to
  the breaker and balancer when it closes. Streams run the same interceptor
  chain as calls, so authentication, authorization and the audit trail cover
  them too, and they export a span with `messages_in` / `messages_out` counts
  plus `tinyrpc_rpc_active_streams`, `tinyrpc_rpc_stream_seconds` and
  `tinyrpc_rpc_stream_messages_total`.
- Server-side interceptor chain (`include/tinyrpc/rpc/interceptor.hpp`,
  `authorization.hpp`, `identity_limit.hpp`, `include/tinyrpc/audit`):
  authentication against a credential table, method-scoped authorization, a
  per-identity quota, per-method rate limiting and a call audit record, each a
  link that runs in the order it was added and may answer instead of calling
  next. Streams run the same chain, so a stream is authenticated, authorized and
  audited exactly as a call is.
- Handler dispatch pools (`include/tinyrpc/rpc/rpc_server.hpp`): async handlers
  run on a pool of exactly `worker_count` threads; a service named in
  `service_workers` gets a pool of its own, so one slow service cannot crowd the
  others; a full queue answers `OVERLOADED` instead of growing the thread count
  behind the operator's back; a per-connection in-flight window turns a burst
  into TCP backpressure; and a request that expires while it waits or runs is
  answered `DEADLINE_EXCEEDED`, with the answer its handler eventually produces
  dropped.
- Multi reactor server (`include/tinyrpc/rpc/rpc_server.hpp`): the server can own
  a reactor pool, accepts on one listener and hands each connection to the next
  reactor round-robin, runs one `run()` thread per reactor, shares one immutable
  service table behind an atomic pointer and exposes per endpoint accept
  counters.
- Client connection pool (`include/tinyrpc/rpc/connection_pool.hpp`): per node  channel pool with a hard connection cap, move-only RAII leases that return the
  channel on scope exit, reuse of connected channels, lazy idle expiry and
  immediate retirement of disconnected channels, plus created / dropped / live /
  idle counters.
- Metrics and HTTP admin service (`include/tinyrpc/metrics`,
  `include/tinyrpc/http`): counter / gauge / histogram registry with labels and
  Prometheus rendering, an OTLP/JSON metrics encoder and a scheduled pusher
  (`otlp_pusher.hpp`) for processes a scrape cannot reach, bounded HTTP/1.x
  request parsing and serialization, a
  reactor served admin endpoint with `/health`, `/ready`, `/metrics`,
  `GET`/`POST` `/admin/config`, `GET` `/admin/status`, `POST` `/admin/drain` and
  `GET` `/admin/audit`, allowlist and range validation with read only keys,
  version bumped snapshots and a change callback, an identity table with
  viewer / operator / admin roles, per identity token sets that can be rotated at
  runtime through `set_identities`, a single `auth_token` shorthand for the
  one-secret deployment plus a
  loopback-only default for the admin plane, an audit record per mutating route
  naming the identity that acted
  into a `RingLog` (paged by `/admin/audit`, redirectable through
  `set_audit_sink`), an optional TLS context for that
  plane (a remote bind needs either TLS or an explicit plaintext opt-in), a
  `/ready` probe that turns `503` as soon as `drain()` begins, and
  `RpcServer::set_metrics` / `publish_metrics` wiring request, failure, status,
  latency, connection, reactor and service metrics into the registry, labeled by
  listening endpoint.
- Synchronous HTTP client (`include/tinyrpc/http/http_client.hpp`): blocking
  client with separate connect / write / read deadlines, `GET` and `POST` with
  automatic `Content-Length`, response parsing into `HttpResponseMessage`,
  `Content-Length` and chunked response framing (trailer discarded, unknown
  transfer codings refused), keep-alive reuse with `reused_request_count()`,
  hostname resolution through the shared `Resolver` with every dialable address
  tried in order, and an optional TLS context that wraps the socket without
  changing any HTTP code above it; `101` upgrades stay refused with
  `HTTP_PROTOCOL_UNSUPPORTED`.
- Service discovery (`include/tinyrpc/registry/registry.hpp`): `FileRegistry`
  reloads a JSON / INI node table on mtime movement, `DnsRegistry` expands a
  name into its addresses (`name#0..#n`), inherits weights, skips names that
  resolve to nothing while counting them, re-resolves every `REGISTRY_DNS_POLL_MS`
  off its own thread through `AsyncResolver` (`include/tinyrpc/net/async_resolver.hpp`),
  and keeps the last answer of a name that has not answered for up to
  `REGISTRY_DNS_MAX_MISSED_POLLS` polls; both publish `RegistryDelta` (added /
  removed / weight-only changed) to `watch()` subscribers through a move-only
  `Subscription`, and the shared `diff_specs` gives both registries the same
  "the table moved" semantics.
- HTTP server keep-alive (`include/tinyrpc/http/http_server.hpp`): one TCP
  connection serves several requests under HTTP/1.x negotiation semantics;
  an idle reused connection is reaped by a `TimerWheel` deadline, each
  connection is capped at `HTTP_KEEP_ALIVE_MAX_REQUESTS_PER_CONNECTION`
  requests, and `Options::keep_alive_enabled = false` restores the legacy
  one-shot mode.
- Trace pipeline (`include/tinyrpc/trace`): one span per request on the server and
  on the channel, one per attempt at the client facade, a `Sampler` whose verdict
  is a hash of the trace id so every hop of a trace agrees without a flag on the
  wire, `LineExporter` and an OTLP/HTTP exporter that encodes an
  `ExportTraceServiceRequest` as JSON by hand, and a `BatchExporter` that moves
  delivery to its own thread with a bounded queue that drops and counts instead of
  blocking a reactor.
- Trace configuration (`include/tinyrpc/trace/config.hpp`): the `[trace]` INI
  section parsed into `TraceOptions` with a range check per key, and
  `make_trace_pipeline` assembling sampler, batcher and OTLP sink from it. A
  document without the section is a disabled pipeline whose accessors are null,
  which is what keeps an untraced deployment at its old request-path cost.
- HTTP/2 gRPC interop (`include/tinyrpc/http2`): an h2c endpoint that answers
  unary gRPC calls, so `grpcurl`, Envoy and the language SDKs can reach a
  service the native protocol does not cover. A complete frame layer
  (`frame.hpp`), RFC 7541 header compression with the full decoder -- all four
  representations, the dynamic table with eviction, Huffman strings -- and a
  conservative encoder (`hpack.hpp`), the length prefix and the sixteen statuses
  with their `ErrorCode` mapping (`grpc.hpp`), and the server itself
  (`server.hpp`): preface detection, SETTINGS with ack, PING, WINDOW_UPDATE,
  RST_STREAM, GOAWAY, HEADERS plus CONTINUATION reassembly, Trailers-Only
  replies for a call refused before it produces a message, `415` for a request
  that is not gRPC, and flow control in both directions so a body or a reply
  larger than the initial 64 KiB window still moves.
- Unit tests (1037 cases across four binaries: 1009 in `tinyrpc_tests`, 9 in the
  echo idlc generated target, 14 in the map/oneof features generated target and
  5 in the streaming stubs generated target) including end to end
  idlc tests that generate message,
  client and server headers from `tests/data/echo.idl` and
  `tests/data/map_oneof.idl` at build time, round trips
  a typed request through the generated client, dispatcher and service, a
  loopback echo round trip through the reactor, framed request/response round
  trips through the connection manager, a typed client stub calling a typed
  dispatcher over real frames, INI parsing against `examples/server.ini`,
  JSON parsing with limit and unicode coverage, load balancer health and
  weighting checks, circuit breaker state transitions, token bucket refill
  behavior, plus codec benchmarks, an end to end unary RPC benchmark (payload
  scaling, pooled channels, 1 to 8 concurrent clients) and five fuzz entry
  points (varint, frame, message, IDL parser, HTTP request parser).

## Packaging

`cmake --install` produces a package a consumer reaches with `find_package` alone, and the
optional components are part of it: they are exported under their own names, not left as
archives a consumer has to find by hand.

```cmake
find_package(tinyrpc 0.1 REQUIRED)                              # header core only
find_package(tinyrpc 0.1 REQUIRED COMPONENTS compression tls)   # with the components
target_link_libraries(app PRIVATE tinyrpc::tinyrpc tinyrpc::compress tinyrpc::tls)
```

What an install contains, per configuration:

| configure | exported targets | archives |
| --- | --- | --- |
| default (`TINYRPC_ENABLE_COMPRESSION=ON`, `TINYRPC_ENABLE_TLS=ON`) | `tinyrpc::tinyrpc`, `tinyrpc::compress`, `tinyrpc::tls` | `libtinyrpc.a`, `libtinyrpc_compress.a`, `libtinyrpc_tls.a`, `libtinyrpc_tls_openssl.a`, `libtinyrpc_tls_mbedtls.a`, plus the third-party statics in `lib/tinyrpc/vendor/` |
| `-DTINYRPC_ENABLE_COMPRESSION=OFF -DTINYRPC_ENABLE_TLS=OFF` | `tinyrpc::tinyrpc` | `libtinyrpc.a` |
| `-DTINYRPC_HEADER_ONLY=ON` | INTERFACE `tinyrpc::tinyrpc` carrying `TINYRPC_HEADER_ONLY=1`; enabled components keep their own targets | no `libtinyrpc.a`; enabled component archives remain |

Two details that make this a package rather than a directory of files. A component that was
not configured is reported as not found: `find_package(tinyrpc COMPONENTS tls)` on a
build with TLS disabled fails at configure time with the component's name in the message,
instead of failing at link time with an unresolved symbol. And the third-party statics the
components were linked against travel with them, so a program that links a component needs
nothing extra installed on the host — the same promise the header core makes.

What an install does *not* contain is just as deliberate: no zstd, zlib, lz4, OpenSSL or
mbedTLS headers in `include/`, and none of their CMake packages in `lib/cmake/`. Those
libraries sit behind the components' own API, so a consumer's `#include <zstd.h>` cannot
silently pick up the copy that happens to be inside this package and shadow the one it
chose.

Every install carries `share/doc/tinyrpc/LICENSE` and
`share/doc/tinyrpc/THIRD_PARTY_NOTICES.md`. The notices file contains the complete
copyright statements and verbatim license texts for every third-party component; Conan
places the same two files under `licenses/`, and the vcpkg port combines them into
`share/tinyrpc/copyright`.

**Packagers.** `-DTINYRPC_DEPS_USE_SYSTEM=ON` resolves zlib, zstd, lz4, OpenSSL and mbedTLS
with `find_package` instead of fetching pinned sources: no network at configure time, and the
versions the packaging system already chose. Nothing is vendored in that configuration; the
installed package config resolves those libraries with `find_dependency` in the consumer's
build instead.

The TLS component always builds both adapters from the pinned sources; there is no
per-backend build switch. The mbedTLS backend needs **3.x**: 2.x cannot negotiate TLS 1.3,
so a system-dependency build asks for `mbedtls/build_info.h` — a 3.x file — and refuses 2.x
at configure time with a message naming the requirement. Packagers whose system mbedTLS is
still 2.x can supply mbedTLS 3.x for `TINYRPC_DEPS_USE_SYSTEM=ON` or disable the component
with `-DTINYRPC_ENABLE_TLS=OFF`.

**Conan** ([conanfile.py](conanfile.py)): `header-only` (default `False`),
`compression` (default `True`) and `tls` (default `True`) form all eight delivery
combinations. A header-only package ships the manifest headers and package metadata without
`libtinyrpc.a` and exports an INTERFACE `tinyrpc::tinyrpc` target with
`TINYRPC_HEADER_ONLY=1`; only a pure header-only package (`header-only=True`,
`compression=False`, `tls=False`) clears compiler/build-type settings from `package_id()`.
The recipe reads the shared support matrix and accepts all ten declared platforms,
including the `Cygwin -> CYGWIN` mapping.

**vcpkg**: [vcpkg/](vcpkg/README.md) carries an overlay port with `header-only`, `compression`
and `tls` features for `linux | osx | freebsd | netbsd | openbsd | windows`. `compression`
and `tls` are default features and `header-only` is opt-in; the port accepts all eight
feature combinations and builds against vcpkg's own zlib/zstd/lz4/openssl/mbedtls.

The gates for all of this install into a throwaway prefix and build a separate project
against it, because a build inside the tree proves nothing about what leaves it:
`scripts/check_package.sh` (compiled-core and header-only installs),
`scripts/check_components.sh <build-dir>` (installed components, consumed by another
project), `scripts/check_system_deps.sh` (the packager shape),
`scripts/check_conan.sh` (all eight Conan combinations) and
`scripts/check_vcpkg.sh <vcpkg-root>` (the overlay port's default and eight combinations).

## Versioning

The release number is written once, in
[`include/tinyrpc/version.hpp`](include/tinyrpc/version.hpp), and CMake reads it from
there, so the installed package config cannot disagree with the headers a program
compiles against. `tinyrpc::version()` reports it at run time, and
`tinyrpc::version_before(major, minor, patch)` is a `constexpr` comparison for code
that keeps a workaround for an older release.

[docs/release_policy.md](docs/release_policy.md) states what a version number
promises: which parts of the tree are covered, how deprecation works, how far back
fixes go, and what has to be true before a tag is cut. [CHANGELOG.md](CHANGELOG.md)
records what each release contains. `scripts/check_version.sh` fails when the header,
the changelog and the release tag disagree, and it runs as its own CI job.

## License

MIT, see [LICENSE](LICENSE). The complete copyright notices and license texts for the
third-party components used by the optional targets, build-time tools and packaging
tools, together with the trademark note for wire format compatibility, are in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). Both files are installed by
`cmake --install` and included in the Conan and vcpkg packages. Nothing outside
`include/` and `tools/` is required to build or use the library.

Every source file in this repository is original work. Copying or adapting
third-party source is prohibited: reference material is limited to public
protocol specifications, standards and algorithm descriptions, and any
contribution must be able to explain where its code came from. Dependencies must
stay under permissive licenses (MIT / BSD / Apache-2.0 / ISC), remain build-time
only, and be recorded in `THIRD_PARTY_NOTICES.md`.
