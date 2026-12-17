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

| feature | what it adds | dependencies |
| --- | --- | --- |
| *(none)* | the compiled core `tinyrpc::tinyrpc` (or the `TINYRPC_HEADER_ONLY` source build) | — |
| `compression` | `tinyrpc::compress` — zstd, gzip, lz4 | `zlib`, `zstd`, `lz4` |
| `tls` | `tinyrpc::tls` — OpenSSL and mbedTLS backends | `openssl`, `mbedtls` |

The port supports `linux | osx`, matching the platforms where the shared
`cmake/support_matrix.json` enables the optional components. The package installs the
manifest headers from `cmake/headers.txt` and exposes `<tinyrpc/tinyrpc.hpp>` as the
single public include entry point.

```sh
vcpkg install "tinyrpc[compression,tls]" --overlay-ports=path/to/tinyrpc/vcpkg/ports
```

Both features are off by default for the same reason they are off in the CMake project: the
core (compiled archive or header-only switch) has no third-party dependency, and a consumer
that never compresses or speaks TLS should not pay for either.

## What the port relies on

`TINYRPC_DEPS_USE_SYSTEM=ON` is what makes this a vcpkg package rather than a source build:
with it, the project resolves zlib, zstd, lz4, OpenSSL and mbedTLS through `find_package`
instead of fetching pinned sources, so the vcpkg graph decides the versions. Both
`scripts/check_system_deps.sh` (the host-packager shape) and `scripts/check_vcpkg.sh` (this
overlay port with `compression` and `tls` enabled) exercise the switch in CI, so the port is
tested rather than an uncoupled recipe.

The port installs `LICENSE` and `THIRD_PARTY_NOTICES.md` together as
`share/tinyrpc/copyright` through `vcpkg_install_copyright`, in addition to the copies
under `share/doc/tinyrpc/` produced by the project's CMake install rules.
