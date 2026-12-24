# Getting started

Build, install and run tinyrpc: the umbrella header is the only include you
need, payload compression and TLS are optional components, and both the
compiled and the header-only delivery modes come from the same source. The
full key reference for configuration lives in [config_spec.md](config_spec.md); this page covers installation and the
first running server and client.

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
[scripts/iwyu_check.sh](../scripts/iwyu_check.sh) runs IWYU over the same flags,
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

## Run the samples

`examples/` holds the two configuration files and the two programs that read them -- the
shortest path from "the file says `enabled = false`" to an answer on the wire:

```bash
cmake -S . -B build -DTINYRPC_BUILD_EXAMPLES=ON
cmake --build build -j
./build/examples/tinyrpc_example_tls_server &   # serves one GET / from examples/server.ini
./build/examples/tinyrpc_example_tls_client     # dials it from examples/client.ini
```

Both programs find their file in the source tree without being told where the checkout is, and
both take a different path as their first argument. The server serves one request and leaves,
so the sample is a program that terminates; the client prints the status line, the body and the
record layer it used, which is the difference between "a request succeeded" and "the `[tls]`
section I wrote is the one that ran". Turning TLS on is the edit described in
[config_spec.md](config_spec.md) section 2.7 -- `enabled`, a `provider`, and the PEM paths --
and `scripts/tls_example_smoke.sh` makes exactly that edit on copies of the shipped files, with
the certificate the tests already carry, then runs the pair on both providers plus the starts
that must be refused. One CI leg runs it, on the tree it just built.

The switch has one requirement: `TINYRPC_BUILD_EXAMPLES=ON` with `TINYRPC_ENABLE_TLS=OFF` is
refused at configure time, naming both switches. `make_assembly` -- which is what turns the
section into a record layer -- lives in the `tinyrpc_tls` archive, so a plaintext build would
otherwise fail on two undefined references from a header and name neither switch.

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

**Conan** ([conanfile.py](../conanfile.py)): `header-only` (default `False`),
`compression` (default `True`) and `tls` (default `True`) form all eight delivery
combinations. A header-only package ships the manifest headers and package metadata without
`libtinyrpc.a` and exports an INTERFACE `tinyrpc::tinyrpc` target with
`TINYRPC_HEADER_ONLY=1`; only a pure header-only package (`header-only=True`,
`compression=False`, `tls=False`) clears compiler/build-type settings from `package_id()`.
The recipe reads the shared support matrix and accepts all ten declared platforms,
including the `Cygwin -> CYGWIN` mapping.

**vcpkg**: [vcpkg/README.md](../vcpkg/README.md) carries an overlay port with `header-only`, `compression`
and `tls` features for `linux | osx | freebsd | netbsd | openbsd | windows`. `compression`
and `tls` are default features and `header-only` is opt-in; the port accepts all eight
feature combinations and builds against vcpkg's own zlib/zstd/lz4/openssl/mbedtls.

The gates for all of this install into a throwaway prefix and build a separate project
against it, because a build inside the tree proves nothing about what leaves it:
`scripts/check_package.sh` (compiled-core and header-only installs),
`scripts/check_components.sh <build-dir>` (installed components, consumed by another
project), `scripts/check_system_deps.sh` (the packager shape),
`scripts/check_conan.sh` (all eight Conan combinations, or one by `--index 0..7`) and
`scripts/check_vcpkg.sh <vcpkg-root>` (the overlay port's default features and eight
combinations, or one by `--index 0..7`). CI runs each chain once, at the fully enabled
combination, and probes the rest only when a manual dispatch asks for all of them.

## Third-party dependencies

Nothing below is linked into the core library. Dependencies for optional features are
fetched or resolved only when the matching option is enabled, and every download pins
an upstream tag and SHA256 checksum. Licences and upstream links are inventoried in
[THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md).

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
  [vcpkg/README.md](../vcpkg/README.md) for the port details.
