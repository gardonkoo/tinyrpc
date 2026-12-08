# tinyrpc

Lightweight header-only C++17 RPC framework. The core library has no external
runtime dependency: INI / restricted JSON / IDL parsing, the frame codec, the
reactor and the connection pools are all implemented in-house.

## Layout

```
include/tinyrpc/        public headers (the whole core library)
  constants.hpp         protocol constants and hard limits
  error_code.hpp        ErrorCode enumeration
  expected.hpp          Expected<T, E> result type (no exceptions)
  util/                 RAII helpers, buffers, bounded lock-free MPSC queue
  codec/                endian, zigzag, varint, frame codec
  idl/                  field types, descriptors, schema, parser, code generator
  log/                  asynchronous logger (lock-free queue, batch writes)
  concurrency/          thread pool (bounded queue, soft growth, idle reclaim)
tools/idlc/             IDL compiler executable (.idl -> typed C++ header)
tests/                  unit tests (gtest)
bench/                  performance benchmarks (google-benchmark)
fuzz/                   fuzz targets (libFuzzer entry points)
cmake/Dependencies.cmake pinned third-party downloads
scripts/build.sh        build helper
```

## Third-party dependencies

Nothing below is linked into the core library; each package is fetched only when
its feature is enabled. Downloads pin an upstream tag and a SHA256 checksum.

| Dependency | Version | Used by | Option | Source |
| --- | --- | --- | --- | --- |
| googletest | v1.14.0 | unit tests | `TINYRPC_BUILD_TESTS` | github.com/google/googletest |
| google-benchmark | v1.9.0 | benchmarks | `TINYRPC_BUILD_BENCHMARK` | github.com/google/benchmark |
| libFuzzer | clang runtime | fuzz targets | `TINYRPC_BUILD_FUZZ` | compiler-rt shipped with clang |

Notes:

- Licenses of the components below are listed in
  [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
- googletest and google-benchmark are downloaded through CMake `FetchContent`.
  If `github.com` is blocked, configure with `-DTINYRPC_DEPS_USE_MIRROR=ON` to
  take googletest from the gitcode mirror instead.
- libFuzzer is a compiler runtime, not a fetched package: clang links it via
  `-fsanitize=fuzzer`. On Ubuntu install it with `sudo apt install
  libfuzzer-18-dev` (or any `libfuzzer-<clang major>-dev`). Without the runtime,
  the same entry points are built with a standalone driver
  (`TINYRPC_FUZZ_STANDALONE=ON`, the default) so CI can replay corpus files.

## Build

```bash
# Release build plus unit tests
scripts/build.sh

# Sanitizer builds
scripts/build.sh asan
scripts/build.sh tsan

# Benchmarks and fuzz targets
scripts/build.sh bench
scripts/build.sh fuzz
```

Straight CMake usage:

```bash
cmake -S . -B build/release -DCMAKE_BUILD_TYPE=Release -DTINYRPC_BUILD_TESTS=ON
cmake --build build/release -j
ctest --test-dir build/release --output-on-failure
```

The core library is header only, so consuming code only needs:

```cmake
add_subdirectory(tinyrpc)
target_link_libraries(your_target PRIVATE tinyrpc::tinyrpc)
```

## IDL compiler

`idlc` parses a `.idl` file and emits a typed header: one `enum class` per enum,
one struct per message, plus `descriptor()`, `to_message()`, `from_message()`
and `encode()` / `decode()` helpers driven by the descriptors.

```bash
build/release/tools/idlc/idlc \
    --input echo.idl \
    --output echo.idl.hpp \
    --namespace demo::echo
```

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

## Logging

```cpp
#include "tinyrpc/log/logger.hpp"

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
#include "tinyrpc/concurrency/thread_pool.hpp"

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

## Implemented so far

- Build system with all project options (tests, benchmark, fuzz, idlc,
  ASAN/TSAN, Werror, debug symbols, log disable).
- `ErrorCode`, `Expected<T, ErrorCode>`, `BufferView`, `Buffer`, `FdGuard`.
- Codec primitives: little endian load/store, ZigZag, Varint with bounded
  decoding, length prefixed strings, RPC frame encode/decode with hard size
  limits and streaming frames rejected as `UNSUPPORTED_FRAME_TYPE`.
- Message codec (`include/tinyrpc/idl`): descriptor driven encoding and decoding
  for `bool`, `int32`, `int64`, `uint32`, `uint64`, `sint32`, `sint64`,
  `fixed32`, `fixed64`, `sfixed32`, `sfixed64`, `float`, `double`, `string`,
  `bytes`, `enum` and nested messages; `optional` / `required` / `repeated`
  labels; packed and unpacked repeated fields; unknown field skipping; limits on
  nesting depth, repeated element count and string size.
- IDL parser (`include/tinyrpc/idl/parser.hpp`): hand written lexer and
  recursive descent parser for `package` / `message` / `enum` / `service`,
  `//` and `/* */` comments, `[packed = true]` field options, two phase
  descriptor construction with duplicate, unknown type and field number
  validation; failures surface as `IDL_*` error codes and clear the schema.
- Async logger (`include/tinyrpc/log/logger.hpp`): bounded multi-producer
  lock-free queue with per-slot sequence numbers, one writer thread draining
  batches, producer-side formatting (`YYYY-MM-DD HH:MM:SS.mmm [LEVEL] tid=...
  file:line message`), atomic hot-swappable level, file sink with size based
  rotation or stderr, blocking back pressure when the queue is full, `flush()`
  barrier, and a synchronous fallback outside the running window.
  `TINYRPC_LOG_DISABLE` compiles every macro to a no-op.
- Reusable bounded MPSC queue (`include/tinyrpc/util/mpsc_queue.hpp`): per-slot
  sequence numbers, CAS producers, single consumer, capacity rounded up to a
  power of two, shared by the logger and the thread pool.
- Thread pool (`include/tinyrpc/concurrency/thread_pool.hpp`): fixed worker
  floor, soft growth under backlog, hard worker cap, full-queue fast failure
  with `RESOURCE_EXHAUSTED`, idle timeout reclamation, drained `stop()`, and
  metrics for pending, completed, rejected and failed tasks. Exceptions are
  contained per task.
- `idlc` code generator (`include/tinyrpc/idl/generator.hpp`, `tools/idlc`):
  emits typed structs and `enum class` declarations, resolves message nesting in
  dependency order, and generates `to_message` / `from_message` / `encode` /
  `decode` helpers over the dynamic message API.
- Unit tests (77 cases) including an end to end idlc test that generates a header
  from `tests/data/echo.idl` at build time and round trips it, plus codec
  benchmarks and four fuzz entry points (varint, frame, message, IDL parser).

Next: `map` and `oneof` field support, INI/JSON parsers, memory pool, epoll
reactor, connection pool, load balancer, HTTP admin service, and wiring message
codecs into the RPC call path.

## License

MIT, see [LICENSE](LICENSE). Third-party components used by the optional test,
benchmark and fuzz targets, together with the trademark note for wire format
compatibility, are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
Nothing outside `include/` and `tools/` is required to build or use the library.

Every source file in this repository is original work. Copying or adapting
third-party source is prohibited: reference material is limited to public
protocol specifications, standards and algorithm descriptions, and any
contribution must be able to explain where its code came from. Dependencies must
stay under permissive licenses (MIT / BSD / Apache-2.0 / ISC), remain build-time
only, and be recorded in `THIRD_PARTY_NOTICES.md`.
