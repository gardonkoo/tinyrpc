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
