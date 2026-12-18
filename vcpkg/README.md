# vcpkg overlay port

This directory is an **overlay port**, not a port tree entry. It builds the checkout it sits
in, and is meant to be used from a clone:

```sh
vcpkg install tinyrpc --overlay-ports=path/to/tinyrpc/vcpkg/ports
```

## Why an overlay rather than a registry entry

A registry port downloads a release archive and pins its SHA512. This project has no release
tag yet, so a portfile written that way would name a tag that does not exist and fail to
install. The portfile therefore points `SOURCE_PATH` at the repository root; when the first
tag is cut, replacing that line with `vcpkg_from_github(...)` and its SHA512 is the only
change needed, and the rest of the file — the options, the feature mapping, the config
fixup — stays as it is.

## Features

The port accepts all eight combinations of three features:

| feature | what it adds | dependencies |
| --- | --- | --- |
| `header-only` | inline core `tinyrpc::tinyrpc` as an INTERFACE target carrying `TINYRPC_HEADER_ONLY=1`; no `libtinyrpc.a` | — |
| `compression` | `tinyrpc::compress` — zstd, gzip, lz4 | `zlib`, `zstd`, `lz4` |
| `tls` | `tinyrpc::tls` — both OpenSSL and mbedTLS backends, selected at runtime | `openssl`, `mbedtls` |

`compression` and `tls` are enabled by default, matching the CMake project; `header-only`
is opt-in. For a pure header-only install with no component archives, disable default
features and enable only `header-only`. The port supports
`linux | osx | freebsd | netbsd | openbsd | windows`, matching the platforms vcpkg can
represent from the shared `cmake/support_matrix.json`; all three capabilities are enabled
on those platforms. The package installs the manifest headers from `cmake/headers.txt` and
exposes `<tinyrpc/tinyrpc.hpp>` as the single public include entry point.

```sh
vcpkg install "tinyrpc[compression,tls]" --overlay-ports=path/to/tinyrpc/vcpkg/ports
```

A consumer that never compresses or speaks TLS can turn the default features off, leaving
the compiled core (or the opt-in header-only switch) with no third-party dependency.

## What the port relies on

`TINYRPC_DEPS_USE_SYSTEM=ON` is what makes this a vcpkg package rather than a source build:
with it, the project resolves zlib, zstd, lz4, OpenSSL and mbedTLS through `find_package`
instead of fetching pinned sources, so the vcpkg graph decides the versions.
`scripts/check_system_deps.sh` (the host-packager shape) and `scripts/check_vcpkg.sh` (this
overlay port across the default features and all eight combinations) exercise the switch
in CI on Linux and Windows, so the port is tested rather than an uncoupled recipe.

The port installs `LICENSE` and `THIRD_PARTY_NOTICES.md` together as
`share/tinyrpc/copyright` through `vcpkg_install_copyright`, in addition to the copies
under `share/doc/tinyrpc/` produced by the project's CMake install rules.
