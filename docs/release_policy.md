# Release policy

What a version number promises, which parts of the tree that promise covers, and how a
release is cut. The numbers live in
[`include/tinyrpc/version.hpp`](../include/tinyrpc/version.hpp); this document is the
rule those numbers follow.

## Where the version is written down

One place, `include/tinyrpc/version.hpp`:

```cpp
#define TINYRPC_VERSION_MAJOR 0
#define TINYRPC_VERSION_MINOR 9
#define TINYRPC_VERSION_PATCH 0
```

Everything else is derived from it:

| Consumer | How it gets the version |
| --- | --- |
| CMake | reads the three macros before `project()` and uses them as `PROJECT_VERSION` |
| Installed package | `tinyrpcConfigVersion.cmake`, generated from `PROJECT_VERSION` |
| C++ code | `tinyrpc::version()`, `tinyrpc::VERSION_MAJOR` / `MINOR` / `PATCH` |
| Release tag | `v<major>.<minor>.<patch>`, e.g. `v0.9.0` |
| Changelog | the topmost `## [x.y.z]` heading after `## [Unreleased]` |

`scripts/check_version.sh` compares the last three and fails when they disagree; it runs
as its own CI job and is part of the release checklist below.

## Versioning scheme

Before `1.0.0`, the version is `0.MINOR.PATCH`:

- **MINOR** — may change behavior or remove a deprecated API. It always says so in
  `CHANGELOG.md` under **Changed**, with a note on what a consumer has to do.
- **PATCH** — bug fixes and internal changes only. Same public API, same wire behavior,
  same configuration keys.

From `1.0.0` the project follows [Semantic Versioning](https://semver.org/spec/v2.0.0.html):
**MAJOR** may break the public API, **MINOR** adds without breaking, **PATCH** fixes
without changing behavior.

The framework version and the wire protocol version are separate. `RPC_PROTOCOL_VERSION`
and `RPC_FRAME_VERSION` in `constants.hpp` describe what goes over the socket and are
only bumped when the bytes change; a framework `MAJOR` bump does not imply a protocol
change, and a protocol change that both sides can negotiate stays within the same frame
version. Peers negotiate a version range and a feature bit set on connect, so a `PATCH`
or `MINOR` release is expected to talk to an older peer without any change.

## What the promise covers

Public, and covered by the versioning rules:

- Everything under `include/tinyrpc/` except `tinyrpc::detail` and headers marked
  internal in their own comment.
- The `idlc` command line flags, and the shape of what it generates (header path
  arguments, the names `<Service>Client`, `<Service>`, `<Service>Dispatcher`).
- Configuration keys documented in [`config_spec.md`](config_spec.md), including their
  defaults and accepted ranges.
- The admin HTTP routes and payloads in [`http_admin_api.md`](http_admin_api.md).
- Metric and span names — they are what dashboards and alerts are written against.
- The CMake package contract: `find_package(tinyrpc <version>)` works with
  `SameMajorVersion` compatibility, and the exported target stays `tinyrpc::tinyrpc`.

Not covered:

- Anything under `tests/`, `bench/`, `fuzz/`, `examples/`, `scripts/`.
- The layout of internal headers, and every symbol in `tinyrpc::detail`.
- Numbers in logs and in metric label values (label *keys* are covered).

## Deprecation

1. Announce it in `CHANGELOG.md` under **Deprecated**, and mark the declaration
   `[[deprecated("use X instead; removed in 0.y.0")]]` in the same release.
2. Keep it working for at least one further minor release — a deprecation never lands in
   the same release that removes the thing.
3. Remove it only in a release that is allowed to break (a `MINOR` before `1.0.0`, a
   `MAJOR` after), with a **Removed** entry naming the release that deprecated it.

## Support

The latest `MINOR` line gets fixes. A `PATCH` for an older line is cut only for a
security defect, and only for the previous `MINOR`, as long as the fix applies without
changing behavior.

## Cutting a release

1. `include/tinyrpc/version.hpp` — bump the numbers. Nothing else in the tree hardcodes
   a version.
2. `CHANGELOG.md` — move everything under `## [Unreleased]` into a new
   `## [x.y.z] - YYYY-MM-DD` section, and add the two comparison links at the bottom.
   The entry is written for a consumer: what changed, why it matters, what to do about
   it.
3. `bash scripts/check_version.sh` — must pass locally. It checks the header against the
   changelog, and against the tag when `HEAD` already carries one.
4. Every job in `.github/workflows/ci.yml` green on `main`. A release is not cut from a
   red tree, and no gate is relaxed to cut one.
5. Annotated tag, tagged from `main` only:
   `git tag -a v0.9.0 -m "tinyrpc 0.9.0" && git push origin v0.9.0`.
6. Release notes are the changelog section verbatim; the tag body is the same text. If
   the notes have to be edited, the changelog is edited first and the tag re-cut — the
   tag is never the only place a change is described.
7. Verify the release from the outside: build against the tag in a fresh clone with
   `TINYRPC_BUILD_TESTS=ON`, run `scripts/check_package.sh` and `scripts/check_conan.sh`,
   and confirm `tinyrpc::version()` prints the tag without the `v`.

## Distribution through Conan

[`conanfile.py`](../conanfile.py) is a Conan 2 recipe for the header-only core. It reads
its version from `include/tinyrpc/version.hpp` — the same header CMake parses — so a
`tinyrpc/0.9.0` reference and a `find_package(tinyrpc 0.9)` in the same build cannot
disagree about what release they are using.

- **Package.** The `include/` tree, `tinyrpcConfig.cmake`, `tinyrpcConfigVersion.cmake`,
  `tinyrpcTargets.cmake` (installed by the project's own rules, not copied by the recipe),
  `LICENSE` under `licenses/`, and the README, changelog and third-party notices.
- **Not packaged.** Payload compression, TLS, `idlc`, the tests, the benchmarks and the
  fuzz targets. Compression and TLS build their archives from pinned upstream sources
  through the project's own CMake, and no recipe can substitute a Conan-provided zlib or
  OpenSSL for those. A consumer that wants either builds from the tag with
  `TINYRPC_ENABLE_COMPRESSION` or `TINYRPC_ENABLE_TLS` — the recipe says so in its own
  docstring so this is not a surprise discovered at link time.
- **Platform.** Linux only. `validate()` rejects any other `os` setting rather than
  shipping a package whose epoll reactor cannot compile.

`scripts/check_conan.sh` is what keeps this honest: it creates the package, then resolves
it from a generated `conanfile.txt`, builds a consumer against `find_package(tinyrpc 0.9
CONFIG)`, runs it, and checks the installed layout and that the package carries no
archives. CI runs it on every change.

**Not published.** The recipe lives in this repository; there is no Conan Center entry
and no private remote. Consumers therefore `conan create` against the tag themselves, or
point a `conan export` at their own remote. Publishing is a separate decision with
separate consequences (a released reference that cannot be withdrawn), so it is not
implied by the recipe existing.

## What is not promised yet

A vcpkg port, and a Windows build. Both would need work that has not been done, and
neither is in the release checklist above.
