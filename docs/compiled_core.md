# From a header-only core to a compiled one

This is the plan issue [#86](https://github.com/gardonkoo/tinyrpc/issues/86) describes,
kept in the tree so it does not live only in a closed browser tab. The numbers below were
measured on `4b0489a` rather than copied from the issue: the issue was written two weeks
and a dozen pull requests earlier, and several of its figures had already drifted.

## 1. Where the tree is now

| Metric | Value on `4b0489a` |
| --- | ---: |
| Public headers | 91 |
| Header lines | 32,248 |
| `src/` translation units | 7 (TLS and compression backends only) |
| `src/` lines | 2,042 |
| `inline` occurrences in headers | 539 |
| Headers over 500 lines | 19 files, 18,758 lines |
| `rpc_server.hpp` | 2,789 lines, 0 templates |
| Test translation units | 91 |

The core is still `add_library(tinyrpc INTERFACE)` (CMakeLists.txt), so "header-only" is
still technically true, and the tree is still technically clean: no ODR hazard, no
third-party header in the public surface, no runtime dependency. The argument is not that
the code is wrong. It is that a delivery model which re-parses 32k lines in every consumer
translation unit has outgrown the code.

## 2. What it costs

Measured with `scripts/compile_cost.sh`'s method: `-fsyntax-only`, fastest of three runs,
project include directory only. The machine is an 8-core x86-64 WSL box with GCC 13.3, so
the absolute numbers are higher than a server's; the column that matters is the third one.

| Probe | Total | Above an empty unit |
| --- | ---: | ---: |
| Empty unit | 31 ms | — |
| `#include <string>` | 462 ms | 431 ms |
| `rpc/rpc_server.hpp` | 4,419 ms | 3,957 ms |
| `rpc/rpc_channel.hpp` | 3,415 ms | 2,953 ms |
| `http2/server.hpp` | 2,225 ms | 1,763 ms |
| `idl/parser.hpp` | 1,745 ms | 1,283 ms |
| `config/json.hpp` | 1,597 ms | 1,135 ms |
| `net/connection.hpp` | 1,587 ms | 1,125 ms |
| `rpc_server.hpp` + `idl/parser.hpp` | 5,777 ms | 5,315 ms |

`rpc_server.hpp` pulls a closure of 33 project headers and 10,538 project lines. Ninety-one
test translation units each pay that, which is why the build is dominated by parsing rather
than codegen, and why "move the bodies to a `.cpp` and keep the includes" — the obvious first
idea — barely helps: the parse is the cost, and the parse is the includes.

Two of these headers have since moved, and the result is worth recording because it is not
what "move the bodies out" would predict:

| Header | Before | After |
| --- | ---: | ---: |
| `config/json.hpp` | 1,597 ms, 569 lines | 706 ms, 139 lines |
| `config/ini.hpp` | not measured, 288 lines | 740 ms, 75 lines |

The 891 ms did not come from moving function bodies; it came from the includes that left the
header together with them. `<charconv>`, `<cmath>`, `<limits>`, `<system_error>` and
`log/logger.hpp` were in `json.hpp` only because the bodies needed them, and the bodies now
live somewhere else. The lesson for the rest of the plan is that the *closure* is the
target, not the line count — which is exactly why `rpc_server` needs pimpl and not merely
out-of-line definitions.

## 3. The shape

```
include/tinyrpc/
    config/json.hpp              declarations; bodies behind TINYRPC_HEADER_ONLY
    detail/config_json_impl.hpp  the bodies, written once
    detail/core_inline.hpp       TINYRPC_CORE_INLINE: `inline` or nothing
src/
    config/json.cpp              includes the detail header once, for the archive
```

Both delivery modes compile the same detail header, so the two cannot describe different
code. One word decides what it means:

* `TINYRPC_HEADER_ONLY` → the macro is `inline`, the public header includes the detail
  header at its end, and a consumer needs nothing but the include tree;
* otherwise → the macro is empty, `libtinyrpc.a` compiles the detail header exactly once,
  and the consumer sees declarations only.

The two macros are mutually exclusive and say so at compile time. A consumer that sets the
header-only switch and also links the archive would otherwise get duplicate symbols from a
linker that has no idea what happened.

Accessors that are a single `return` stay in the class: they are cheaper than the call an
out-of-line definition would add, and a header is allowed to carry them.

## 4. Order, and what each slice is worth

Steps 1 and 6 are independent of everything else; 2a can land before any pimpl work,
because `ConnectionManager` taking a `Reactor&` still accepts an `EpollReactor&`.

| # | Slice | Depends on | Size |
| --- | --- | --- | --- |
| 0 | This document and `cross_platform.md`, numbers backfilled | — | done |
| 1 | Build scaffolding, `config/json` + `config/ini` out of line, header-only gate | — | done |
| 2a | `net/reactor.hpp`, `EpollReactor : Reactor`, net layer takes `Reactor&` | — | medium |
| 2b | The five server files take `Reactor&`, 22 raw `EPOLL*` uses become `EventMask`, `accept_socket()` | 2a | medium |
| 3 | One `PeriodicTimer` instead of four, `Wakeup` seam for `eventfd` | 2a | medium |
| 4 | `idl/parser` (1,633 lines) and `idl/loader` out of line | 1 | medium |
| 5a | `rpc_server` pimpl (2,789 lines, 93 in-class bodies) | 1, 2b | high |
| 5b | `rpc_channel` + `rpc_client` pimpl | 5a | medium-high |
| 6 | `ubuntu-22.04` and `centos-stream:9` legs, `cmake` + `ctest` only | — | low |
| 7 | macOS: `KqueueReactor`, `EVFILT_TIMER`, `macos-latest` leg | 2b, 3, 4 | high |
| 8 | Windows: `SocketHandle`, `SelectReactor`, error mapping | 1, 2b | very high |

Two ordering decisions are worth recording because the issues had them the other way:

**Reactor before pimpl.** Issue #88 asks for the `Reactor` interface and the pimpl pass
together, on the grounds that the same private members move either way. But extracting the
interface needs no pimpl at all — it is a base class and a keyword on seven constructor
signatures — while `rpc_server`'s pimpl is the single largest item in either plan. Doing
them "together" means the first day of the refactor is spent in its heaviest file. Doing
the interface first costs one extra visit to `rpc_server.hpp` and `http_server.hpp`, both of
which the pimpl pass rewrites anyway.

**`idl/parser`, not `config/json`, is the pilot that proves the win.** The issue proposes
`json.hpp` because it has no state to hide. It has no state to hide because it is a value
type — `JsonValue` carries its data and consumers copy it — so pimpl does not apply to it,
and its 1,135 ms comes mostly from `log/logger.hpp` rather than from its own bodies. It was
still the right *first* unit, because it is small and self-contained and what slice 1 had to
prove was the mechanism, not the number. `idl/parser` is where the number becomes visible.

## 5. What the header-only mode has to be gated by

The mode is only as good as the gate behind it, and one translation unit is not a gate: a
definition that lost its `inline` compiles and links perfectly until a second unit includes
the same header. `tests/header_only_link_first.cpp` and `header_only_link_second.cpp` are
therefore two units linked into one executable, both including the same implementation
headers, and the `header-only build` CI job builds that plus `tinyrpc_conformance` — the
target written against the public headers only, which is the other half of the claim.

## 6. Pitfalls this document has already hit

* **The switch is not a per-target choice.** `TINYRPC_LOG_DISABLE` and
  `TINYRPC_ENABLE_REFLECTION` used to be `INTERFACE` definitions, which was correct while
  every body was a header. With an archive they have to be `PUBLIC`, or the archive is
  compiled with the switch off and the consumer's headers with it on — a reflection handler
  that exists in one and not the other, failing as `SERVICE_NOT_FOUND` with nothing to
  attribute it to.
* **Sanitizer and coverage flags belong on the archive.** They are applied to the core
  target as well, or every line that moved out of a header silently stops being
  instrumented and starts being uncounted.
* **Template and `constexpr` code does not move.** `codec/*`, `idl/generator.hpp`,
  `idl/binary_codec.hpp` and `expected.hpp` stay where they are.
* **`install(TARGETS ...)` already exports every archive the build produced.** The issue's
  "only the INTERFACE target is exported" was true when it was written and is not true now;
  what remains is that the core has to be a real target to appear in that list at all.