# Release policy

What a version number promises, which parts of the tree that promise covers, and how a
release is cut. The numbers live in
[`include/tinyrpc/version.hpp`](../include/tinyrpc/version.hpp); this document is the
rule those numbers follow. The stability tiers, directory/namespace boundary and API
conventions are defined in [`public_api.md`](public_api.md).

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
or `MINOR` release is expected to talk to an older peer without any change. The native
session contract, HTTP/gRPC profiles and adapter boundaries are defined in
[`wire_protocol.md`](wire_protocol.md) and [`http_protocol.md`](http_protocol.md).

## What the promise covers

Public, and covered by the versioning rules:

- The public entry point `<tinyrpc/tinyrpc.hpp>` and the headers marked `public` in
  [`cmake/headers.txt`](../cmake/headers.txt), with the stability tiers and directory
  rules defined in [`public_api.md`](public_api.md). The manifest drives installation,
  standalone-header checks and packaging tests; headers marked `internal` and anything
  under `internal/` or `detail/` are shipped only because public templates and
  header-only mode need them and are not stable API.
- Extension SPI interfaces only when they are explicitly designated as SPI and documented
  with their lifecycle, threading and capability rules; an abstract class or virtual
  method is not an SPI commitment by itself. The supported SPIs and protocol-adapter
  boundary are listed in [extensibility.md](extensibility.md).
- The `idlc` command line flags, and the shape of what it generates (header path
  arguments, the names `<Service>Client`, `<Service>`, `<Service>Dispatcher`).
- Configuration keys documented in [`config_spec.md`](config_spec.md), including their
  defaults and accepted ranges.
- The admin HTTP routes and payloads in [`http_admin_api.md`](http_admin_api.md).
- Metric and span names — they are what dashboards and alerts are written against.
- The CMake package contract: `find_package(tinyrpc <version>)` works with
  `SameMajorVersion` compatibility, the exported target stays `tinyrpc::tinyrpc`, and the
  component names `tinyrpc::compress` and `tinyrpc::tls` mean the same thing in every
  package shape (bundled statics, system dependency, Conan, vcpkg). A component that a
  package does not carry is reported as not found at configure time.

Not covered:

- Anything under `tests/`, `bench/`, `fuzz/`, `examples/`, `scripts/`.
- The layout, paths, namespaces and symbols of internal headers under `internal/` or
  `detail/`, every symbol in `tinyrpc::internal` or `tinyrpc::detail`, and the internal
  C ABI in `include/tinyrpc/net/tls/internal/provider_abi.h`.
- Third-party TLS backend extensions; TLS support is limited to the bundled OpenSSL and
  mbedTLS adapters, both built when `TINYRPC_ENABLE_TLS=ON` and selected at runtime.
- Numbers in logs and in metric label values (label *keys* are covered).

Compatibility is source-level, not a C++ binary ABI promise: rebuilding against matching
headers and archives is required when the compiler, standard library, build flags,
feature macros or delivery mode change. The two delivery modes (`TINYRPC_HEADER_ONLY`
and the compiled core) are mutually exclusive and must not be mixed in one process; see
[`public_api.md`](public_api.md#build-modes-feature-macros-and-packages).

## Deprecation

1. Announce it in `CHANGELOG.md` under **Deprecated**, and mark the declaration
   `[[deprecated("use X instead; removed in 0.y.0")]]` in the same release.
2. Keep it working for at least one further minor release — a deprecation never lands in
   the same release that removes the thing.
3. Remove it only in a release that is allowed to break (a `MINOR` before `1.0.0`, a
   `MAJOR` after), with a **Removed** entry naming the release that deprecated it.
4. Skip the window only when nothing can reach the thing: a header, type, constant or
   configuration section that no code path consumes and no published build could have
   exercised is removed outright, with a **Removed** entry saying why the window was skipped.
   The bar is "unreachable", not "unpopular" -- a reachable API still gets its deprecated
   release first.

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
   `TINYRPC_BUILD_TESTS=ON`, run `scripts/check_package.sh`, `scripts/check_conan.sh`
   and `scripts/check_vcpkg.sh`, and confirm `tinyrpc::version()` prints the tag without
   the `v`.

## Distribution through Conan and vcpkg

[`conanfile.py`](../conanfile.py) is a Conan 2 recipe. It reads its version from
`include/tinyrpc/version.hpp` — the same header CMake parses — so a `tinyrpc/0.9.0`
reference and a `find_package(tinyrpc 0.9)` in the same build cannot disagree about what
release they are using.

- **Package.** The `include/` tree installed from `cmake/headers.txt`, including the
  public umbrella header `<tinyrpc/tinyrpc.hpp>`, `tinyrpcConfig.cmake`,
  `tinyrpcConfigVersion.cmake`, `tinyrpcTargets.cmake`,
  `tinyrpcVendored.cmake` (installed by the project's own rules, not copied by the
  recipe), `LICENSE` and `THIRD_PARTY_NOTICES.md` under `licenses/` (the CMake install
  also places both under `share/doc/tinyrpc/`), and the README and changelog. The core is
  `tinyrpc::tinyrpc`.
- **Options and components.** `header-only` (default `False`), `compression` (default
  `True`) and `tls` (default `True`) form all eight delivery combinations. With
  compression or TLS enabled, the package carries that component's archives and the
  third-party statics they were built against, and offers `tinyrpc::compress` /
  `tinyrpc::tls` as Conan components. The package is self-contained either way: a Conan
  consumer of a component needs no `conanfile.txt` entry for zlib, zstd, lz4, OpenSSL or
  mbedTLS.
- **Header-only packages.** `header-only=True` ships the manifest headers, CMake config
  files, `LICENSE` and `THIRD_PARTY_NOTICES.md` without `libtinyrpc.a`, and exports an
  INTERFACE `tinyrpc::tinyrpc` target carrying `TINYRPC_HEADER_ONLY=1`. `package_id()`
  clears compiler/build-type settings only for the pure header-only combination
  (`header-only=True`, `compression=False`, `tls=False`); component archives keep their ABI
  settings.
- **Not packaged.** `idlc`, the tests, the benchmarks and the fuzz targets.
- **Platform.** The supported matrix is declared once in
  [`cmake/support_matrix.json`](../cmake/support_matrix.json) and read by CMake,
  `conanfile.py` and `scripts/check_packaging_metadata.sh`. All ten platforms — Linux,
  Darwin, FreeBSD, NetBSD, OpenBSD, DragonFly, SunOS, AIX, Windows and CYGWIN — declare
  `core=true`, `compression=true` and `tls=true`. Conan's `validate()` maps `Macos` to
  `Darwin` and `Cygwin` to `CYGWIN` and supports every resulting combination, all eight of
  which are buildable on Linux and Windows; CI proves the fully enabled one per change and
  walks the other seven only when a manual dispatch asks for them.

[vcpkg/](../vcpkg/README.md) carries an overlay port with `header-only`, `compression` and
`tls` features (all eight combinations), built against vcpkg's own
zlib/zstd/lz4/openssl/mbedtls through `TINYRPC_DEPS_USE_SYSTEM=ON`. `compression` and
`tls` are default features and `header-only` is opt-in. Its `vcpkg.json` supports
`linux | osx | freebsd | netbsd | openbsd | windows`, and
`scripts/check_packaging_metadata.sh` keeps its version and feature contract in step with
`include/tinyrpc/version.hpp` and `cmake/support_matrix.json`. Its `vcpkg_install_copyright`
call installs `LICENSE` and `THIRD_PARTY_NOTICES.md` together as
`share/tinyrpc/copyright`, and the CMake install also places both under
`share/doc/tinyrpc/`. It is an overlay rather than a registry entry because a registry
portfile pins a release archive and its SHA512, and there is no tag to pin yet.

`scripts/check_conan.sh` is what keeps this honest: for whichever
`header-only/compression/tls` combinations it is asked for -- all eight with no argument,
one by `--index 0..7`, or an explicit triple -- it creates the package, resolves it from a
generated `conanfile.txt`, builds a consumer against `find_package(tinyrpc 0.9 CONFIG)`,
runs it, checks the installed layout (no `libtinyrpc.a` for header-only, no archives for a
core-only package), and consumes a copied package from a relocated path.
`scripts/check_package.sh` covers the compiled-core and header-only `cmake --install`
shapes, the umbrella-only consumer, prefix relocation and the CPack archive;
`scripts/check_components.sh` and `scripts/check_system_deps.sh` cover the two optional
`cmake --install` shapes, while `scripts/check_vcpkg.sh` installs the overlay port across
the default features and all eight combinations and builds the same separate component
consumer against vcpkg's packages after moving the installed tree. CI runs the fully enabled
combination on Linux and Windows on every packaging run and walks the other seven only when a
manual dispatch asks for all of them, while the relevant shapes cover the other tiers.

**Not published.** The recipe lives in this repository; there is no Conan Center entry
and no private remote. Consumers therefore `conan create` against the tag themselves, or
point a `conan export` at their own remote. Publishing is a separate decision with
separate consequences (a released reference that cannot be withdrawn), so it is not
implied by the recipe existing.

## What is not promised yet

Native Windows and Cygwin support the compiled core, header-only core, compression and
TLS with the IOCP / POSIX backend selected by CMake; `cmake/support_matrix.json` is the
single source for the supported platform/feature matrix and declares all three capabilities
on all ten platforms. The vcpkg port is an overlay port only — it has no registry entry,
which is a separate decision with its own review.
