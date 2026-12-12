# Third-party notices

tinyrpc itself is released under the MIT license; see [LICENSE](LICENSE).

No third-party source code is vendored in this repository. The test and benchmark
components below are downloaded at configure time into the build tree (git-ignored)
and are used only by optional targets; the build-time tools listed afterwards are
neither downloaded nor redistributed, they come from the platform. The header-only
core in `include/tinyrpc` and the generated code emitted by `idlc` contain only
original code.

| Component | Version | License | Used by | Upstream |
| --- | --- | --- | --- | --- |
| GoogleTest | v1.14.0 | BSD-3-Clause | unit tests (`TINYRPC_BUILD_TESTS`) | https://github.com/google/googletest |
| Google Benchmark | v1.9.0 | Apache-2.0 | benchmarks (`TINYRPC_BUILD_BENCHMARK`) | https://github.com/google/benchmark |

## Build-time tools

These are run against this repository's own sources by the `format`, `includes`
and `fuzz` workflows. They are installed by the developer or by CI from the
platform package manager (or, for honggfuzz, built from a pinned tag); nothing of
them is copied into the repository or into a build artifact, and no fuzz target
links one.

| Tool | Version the gates expect | License | Used by | Upstream |
| --- | --- | --- | --- | --- |
| clang-format | 18 | Apache-2.0 WITH LLVM-exception | `format` gate | https://github.com/llvm/llvm-project |
| include-what-you-use | 0.21 (clang 17) | BSD-3-Clause (University of Illinois/NCSA) | `includes` gate (`TINYRPC_ENABLE_IWYU`) | https://github.com/include-what-you-use/include-what-you-use |
| honggfuzz | 2.6 | Apache-2.0 | `fuzz` gate (`TINYRPC_BUILD_FUZZ`) | https://github.com/google/honggfuzz |

## What gets distributed

- The header-only library is plain original source code and links nothing.
- `idlc` links no third-party code.
- Test, benchmark and fuzz executables link the components above. If you
  redistribute such binaries, ship the matching license text and, for
  Apache-2.0 components, the upstream `NOTICE` file if one is provided.

## Trademarks

Protocol Buffers is a trademark of Google LLC. tinyrpc implements the same wire
encoding rules for the subset of types it supports, independently and from
scratch; it is not affiliated with, endorsed by, or derived from Google's
implementation. GoogleTest and Google Benchmark are trademarks of Google LLC;
they are used here only as build-time test dependencies.

## zstd (optional)

`facebook/zstd` v1.5.6, BSD-3-Clause, fetched from source by
`cmake/Dependencies.cmake` and linked **statically** (`libzstd_static`) by the
optional `tinyrpc_compress` component. The library is only obtained when
`TINYRPC_ENABLE_COMPRESSION=ON`; a build that leaves it off links nothing beyond
the standard library, which is the core's zero-dependency default.

## zlib (optional)

`madler/zlib` v1.3.1, zlib license, fetched from source by `cmake/Dependencies.cmake`
and linked **statically** (`zlibstatic`) by the optional `tinyrpc_compress` component —
see the zstd entry above for the component's terms. Upstream's own CMake builds a shared
library as well; its install destinations are redirected into the build tree so the
installed package never grows a `libz.so`.

## lz4 (optional)

`lz4/lz4` v1.9.4, BSD-2-Clause, fetched from source and compiled into
`tinyrpc_lz4_static` by `cmake/Dependencies.cmake` for the optional compression
component. The library is four C files with no generated header, and building them here
keeps upstream's install rules out of the consumer's prefix.

## OpenSSL (optional)

`openssl/openssl` 3.5.4, Apache-2.0, built from source by `cmake/Dependencies.cmake` through
an ExternalProject (`perl Configure no-shared`) and linked **statically** as
`libssl.a`/`libcrypto.a` by the optional `tinyrpc_tls_openssl` backend. Only obtained when
`TINYRPC_ENABLE_TLS=ON`; `no-shared` is what keeps a host from needing `libssl.so`, and
`TINYRPC_TLS_USE_SYSTEM` is the way to reuse archives a distribution already ships.

Nothing in the public include tree includes an OpenSSL header: the backend is reached
through the C ABI in `include/tinyrpc/net/tls/provider_abi.h`, and the library is a private
link dependency of `tinyrpc_tls_openssl`. Apache-2.0 section 4(d) asks that a `NOTICE` file
be retained when upstream provides one; OpenSSL ships none, so the obligation here is the
license text itself, which must accompany any redistribution of a binary that links these
archives.

## mbedTLS (optional)

`Mbed-TLS/mbedtls` 3.5.2, Apache-2.0, fetched from source by `cmake/Dependencies.cmake` and
linked **statically** as `libmbedtls`/`libmbedx509`/`libmbedcrypto` by the optional
`tinyrpc_tls_mbedtls` backend, for the same `TINYRPC_ENABLE_TLS=ON` component as OpenSSL.

The version is pinned deliberately: 3.6 moved the test framework and the PSA crypto provider
into git submodules, so a plain source tarball cannot be configured, while 3.5 is the last
line that builds from an archive alone and the first with TLS 1.3. As with OpenSSL, no
`mbedtls/` header appears in the public include tree.
