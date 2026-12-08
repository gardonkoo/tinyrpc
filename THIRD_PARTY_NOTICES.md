# Third-party notices

tinyrpc itself is released under the MIT license; see [LICENSE](LICENSE).

No third-party source code is vendored in this repository. Every component below
is downloaded at configure time into the build tree (git-ignored) and is used
only by optional test, benchmark and fuzz targets. The header-only core in
`include/tinyrpc` and the generated code emitted by `idlc` contain only original
code.

| Component | Version | License | Used by | Upstream |
| --- | --- | --- | --- | --- |
| GoogleTest | v1.14.0 | BSD-3-Clause | unit tests (`TINYRPC_BUILD_TESTS`) | https://github.com/google/googletest |
| Google Benchmark | v1.9.0 | Apache-2.0 | benchmarks (`TINYRPC_BUILD_BENCHMARK`) | https://github.com/google/benchmark |
| libFuzzer (compiler-rt) | clang runtime | Apache-2.0 WITH LLVM-exception | fuzz targets (`TINYRPC_BUILD_FUZZ`) | https://github.com/llvm/llvm-project |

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
