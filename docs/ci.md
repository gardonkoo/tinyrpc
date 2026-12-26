# Continuous integration

The CI entry point is `.github/workflows/ci.yml`. It classifies the change, calls the
platform/quality/packaging reusable workflows, and exposes one aggregate check named
`ci-required`. Branch protection should require only `ci-required`; the jobs inside the
called workflows stay visible for diagnosis.

## Tiers

| Tier | Trigger | What runs |
| --- | --- | --- |
| `pr` | Pull request without `ci:full` | Representative coverage: gcc/clang release and sanitizer legs on x86-64, macOS, FreeBSD, Solaris, one Windows MSVC leg, one Cygwin poll leg, formatting, standalone headers, IWYU over the reached translation units, clang-tidy shards, installed-package smoke, a 30-second fuzz smoke, and packaging/TLS jobs at the fully enabled combination when the changed paths ask for them |
| `full` | Push to `main`, nightly schedule (`43 1 * * *`), `workflow_dispatch`, `ci:full` label, or any CI/build-system change | All 6 Linux test combinations, MinGW, Cygwin poll + IOCP, distro containers, coverage, all fuzz targets on both compilers, fault injection, Conan, vcpkg and system-deps packaging at the fully enabled combination, both TLS backends, benchmark gate and the 10-minute soak |

The Linux matrix is x86-64 only. The arm64 legs ran on `ubuntu-24.04-arm` and were the
slowest and least reliable entries, while nothing in the tree is architecture specific:
the library is header-only C++, and what actually varies — platform, sanitizer, toolchain —
is pinned by legs that stay. A leg earns its wall clock only when it can fail for a reason
no other leg can, so arm64 comes back when architecture-specific code does.

The full tier keeps every platform, backend, compiler, sanitizer, fuzz target, packaging
channel and optional job that existed before, plus the fault-injection, benchmark and
soak gates. A documentation-only PR skips build/test jobs and runs only the
changed-paths/version checks plus the aggregate `ci-required` gate; an empty diff, a
failed diff, or an unrecognized path selects the full tier, never a reduced one.

The classifier is `scripts/ci_classify.py`, called from the `changes` job. It emits
`tier`, `code`, `docs`, `core_net`, `http_grpc`, `packaging`, `ci`, `tls_compress` and
`windows`. Packaging recipes, system dependency checks and TLS/compression jobs run on
a normal pull request only when those path flags are set; a full-tier run includes
them unconditionally. CI and build-system changes force the full tier.

Packaging proves one combination everywhere except when a manual dispatch asks for the rest.
Each chain — Conan and vcpkg, on Linux and on Windows — is a single job, and that job builds
the fully enabled combination (`header-only=False`, `compression=True`, `tls=True`) on a pull
request, on `main` and on the nightly schedule. A `workflow_dispatch` run with
`packaging_combinations: all` proves all eight instead, as eight parallel jobs, because eight
serial combinations cannot fit in the 360-minute job ceiling on Windows. Seven of the eight are
strict subsets of the fully enabled one, so proving them per change bought nothing but
thirty-two full builds of the same library; what the subsets actually check — that a package
with a feature off carries none of its archives — is a release question.

## Workflows

- `.github/workflows/ci-linux.yml` — Linux test matrices, macOS, FreeBSD, Solaris,
  Ubuntu 22.04 and CentOS Stream 9 containers, header-only build. Its caller job in `ci.yml` is
  named `unix`, so the checks it reports read `unix / <job>`: the workflow covers six systems and
  naming the caller `linux` is what made the macOS leg arrive as `linux / macos / clang`.
- `.github/workflows/ci-windows.yml` — MSVC and MinGW UCRT64.
- `.github/workflows/ci-cygwin.yml` — the three Cygwin backends (`poll`, `winpoll`, `iocp`).
  `windows-cygwin-env` installs Cygwin once into a fixed root (`C:\cygwin64`) and publishes it
  as a cache entry keyed on the package list; the three backend jobs restore that same root in
  parallel instead of installing again, then run `.github/actions/cygwin-build`, which builds
  the compiled core (`TINYRPC_HEADER_ONLY=OFF`), restores/saves dependency and ccache entries
  per backend, and runs `ctest --parallel`. All three Cygwin checks are required on a pull
  request; `iocp` is no longer full-tier only, because the shared root keeps the parallel wall
  clock close to a single leg. They live in their own workflow so one red backend can be
  re-run alone (see [Re-running one slow leg](#re-running-one-slow-leg)). The fetched
  dependencies -- OpenSSL, zlib, zstd, lz4 -- are cached once for all three legs, because they
  are built from `CMakeLists.txt` and `cmake/` and the backend switch never reaches them. The
  compiler cache stays per backend: `-DTINYRPC_IO_BACKEND` is a compile definition on every
  translation unit, so no two legs can produce the same ccache key.
- `.github/workflows/ci-quality.yml` — version, format, socket seam, standalone
  headers, IWYU, clang-tidy, coverage (full tier), fuzz smoke/full, focused fault-injection
  cases.
- `.github/workflows/ci-packaging.yml` — installed package, Conan, vcpkg, system
  dependencies and both TLS backends. Conan and vcpkg are one job per platform at the
  fully enabled combination; the other seven run only when a manual dispatch asks for all.
- `.github/workflows/benchmark.yml` and `.github/workflows/soak.yml` — reusable
  full-tier gates, also dispatchable manually.

Linux test legs run through `.github/actions/linux-build-test`, which owns dependency
and ccache keys per arch/toolchain/mode and prints `ccache --show-stats` on every run.
MSVC and MinGW cache `_deps`; MSVC and Cygwin run `ctest --parallel`.

The `grpc-interop` job is the one leg whose client is not built from this tree: a fixture server
with `TINYRPC_BUILD_INTEROP=ON`, a pinned `grpcurl` and the `grpc-go` program under
`tools/grpc_interop/`. It is what turns "our client accepts what we send" into a claim about a real
client. The job lives in `ci-linux.yml`, so `ci-required` depends on the `unix` caller; the harness
it runs is described in [docs/grpc_interop.md](grpc_interop.md).

Two gates keep the address-family work of #165 from eroding. `scripts/check_socket_family.sh`
runs in the quality tier and asks two questions. The first fails when `AF_INET`, `AF_INET6`,
`sockaddr_in`, `sockaddr_in6` or an `in_addr` appears outside `net/socket.hpp`, `net/internal/`
and `tests/`: everything above the seam is supposed to hold a `SocketAddress`, and a stray
`AF_INET` at a new call site compiles and tests green while becoming a second opinion about what
v4 means. The second fails the same way for a raw `recv`, `send`, `accept`, `sendmsg` or `WSASend`
call outside those three paths: a transport that spells the io itself behind a `#if` is the other
half of the same bug, two copies of one function body where each has to be right on its own.
`scripts/v6_gate.sh` runs on the gcc/release x86-64 Linux leg, after the tree it built has already
passed `ctest`: every v6 case
skips when the host cannot bind `::1`, which is honest everywhere except on the leg whose job is to
prove v6 works, so the gate probes the loopback itself, runs the v6 surface and fails on a single
`SKIPPED` line. `docs/configuration.md` records the policy both are guarding.

## Local reproduction

```bash
bash scripts/build.sh --toolchain gcc release
bash scripts/build.sh --toolchain clang san
setarch "$(uname -m)" -R bash scripts/build.sh --toolchain clang tsan
bash scripts/coverage.sh
bash scripts/fault_injection.sh build/gcc/release
bash scripts/tidy.sh --changed --base origin/main --shard 1/2
bash scripts/iwyu.sh --changed --base origin/main
bash scripts/check_headers.sh --toolchain gcc
bash scripts/check_package.sh
python3 scripts/check_docs_links.py
```

Cygwin (inside Cygwin bash):

```bash
CCACHE_DIR="$PWD/.ccache" bash scripts/ci_cygwin.sh --backend poll --build-dir build/cygwin
CCACHE_DIR="$PWD/.ccache" bash scripts/ci_cygwin.sh --backend iocp --build-dir build/cygwin-iocp
```

Windows:

```powershell
cmake -S . -B build/msvc -G "Visual Studio 17 2022" -A x64 -DCMAKE_BUILD_TYPE=Release `
  -DTINYRPC_BUILD_TESTS=ON -DTINYRPC_BUILD_IDLC=OFF `
  -DTINYRPC_BUILD_BENCHMARK=OFF -DTINYRPC_BUILD_FUZZ=OFF `
  -DTINYRPC_ENABLE_COMPRESSION=ON -DTINYRPC_ENABLE_TLS=ON
cmake --build build/msvc --config Release --parallel
ctest --test-dir build/msvc -C Release --output-on-failure --parallel $env:NUMBER_OF_PROCESSORS
```

## Quality gates and tolerances

- **Docs links**: `scripts/check_docs_links.py` resolves every relative link and
  image target across the tracked markdown and checks each `#fragment` against the
  destination page's headings. It runs on every pull request, including a
  documentation-only one, because a page nobody builds is a page nobody validates.
  Text inside fenced blocks and inline code is skipped.
- **Coverage**: `scripts/coverage.sh` runs the full suite and enforces the 90% library
  line floor. It runs in the full tier; run it locally before opening a PR.
- **Fuzz**: PR tier runs the first declared target for 30 seconds as a smoke; full tier
  runs every target on gcc and clang for 60 seconds each. Targets are read from
  `fuzz/CMakeLists.txt` via `scripts/fuzz.sh --list-targets`.
- **Fault injection**: `scripts/fault_injection.sh` runs the focused cases covering
  peer disconnect, slow readers, malformed frames, timeouts, drain and reconnect. It
  runs in the full tier and uploads `fault-injection-report.txt`.
- **Narrowed quality passes**: clang-tidy and include-what-you-use both analyse one
  translation unit at a time, and on a pull request both are given only the units the
  change reaches (`scripts/changed_tus.py`, shared by `scripts/tidy.sh --changed` and
  `scripts/iwyu.sh --changed`). The walk follows the include graph in both spellings, so
  a changed nested header drags in its includers; a change to the build definition, the
  check set, the drivers or an IDL document re-aims every unit and falls back to the full
  pass, and every push to `main` takes the full pass. A narrowed pass can cost time, never
  coverage.
- **What the include gate accepts**: `scripts/iwyu_check.sh` fails on the remove class only -- a
  `- #include` line IWYU lists under "should remove these lines", in the translation unit being
  compiled. The add class is advice, not a verdict. The advice comes out in portable headers
  because the launcher loads a mapping set: the four files IWYU 0.21 ships
  (`gcc.stl.headers.imp`, `gcc.symbols.imp`, `gcc.libc.imp`, which is what answers
  `<asm/errno.h>` with `<errno.h>`, and `stl.c.headers.imp`, which keeps `<cstdint>` from being
  rewritten as `<stdint.h>`), plus this repository's own `scripts/iwyu.libstdcxx.imp`, which maps
  the libstdc++ 13 internals the 0.21 set predates (`<bits/chrono.h>`, `<bits/std_function.h>`,
  `<bits/socket_type.h>`). Without that last file a unit that includes `<chrono>` is told to
  include `<bits/chrono.h>` and to drop `<chrono>`. A missing mapping file is a configure error,
  not a reason to analyse with a different rule book. Two rules follow for anyone reading the
  report. Do not add a header the unit already reaches in the other spelling -- `<cstdint>` next
  to a proposed `<stdint.h>`, `<cstdio>` next to `<stdio.h>` -- the duplicate satisfies nothing
  and the gate sees one include where the source now has two. And do not act on a block
  attributed to a header rather than to the `.cpp`: the launcher judges the translation unit
  only, because for a header-only library IWYU's view of a header is the view from one
  instantiation, which yields removals that do not compile (a type named only in a template
  signature looks unused). A unit may also say `// IWYU pragma: keep` on an include it wants for
  a reason the tool cannot see; `tests/log_rotating_file_test.cpp` does that for `<cstddef>`,
  which names the type it counts in even though `<cstdio>` would also lend it.

- **Soak**: `scripts/soak.sh` repeats the suite and fails if RSS grows by more than
  `max(25%, 32 MiB)` or the open descriptor count grows by more than 8. It ends inside
  the budget it was given rather than one pass past it, and it writes the growth table
  from the samples it has before returning, including when a signal stops the run --
  otherwise the step dies with an exit code and nothing to read. The summary is written
  to `$GITHUB_STEP_SUMMARY` and uploaded as `soak-report`.
- **Benchmark**: `scripts/bench_gate.py check` compares against
  `bench/baseline.json` using each benchmark's recorded `tolerance_percent` (default
  25%). Results are in the step summary and uploaded as `benchmark-report`; a
  benchmark without a baseline entry is printed and not judged.
- **Timing**: `ci-required` runs `scripts/ci_metrics.py`, writes the per-job wall time
  and runner-minute totals to `$GITHUB_STEP_SUMMARY`, and uploads `ci-metrics.json`.
  These numbers are the before/after record for CI cost and the critical path.
- **Unavailable runners**: `cancelled` and `abandoned` each cover two unrelated events, and
  `ci-required` tells them apart before deciding; `abandoned` is what a called workflow reports
  when its legs were torn down, so it reaches the gate as one more word for the same pair. A leg
  that ended after a runner began a step is a verdict on the change and stays red. A leg whose
  jobs all ended before any step began is a fact about the hosted pool, so it does not turn the
  gate red: the jobs API is asked which jobs under the gate ever began a step (a job the pool
  never placed carries no `started_at`, and a job that never began one carries no steps), and the
  step summary names each gate the run still owes a verdict on. An answer that names no job for
  the gate at all stays red rather than green, because an unreadable answer is not an acquittal.
  That keeps a scarce label from reading as either a pass or a code failure, and it leaves the
  gap visible instead of silent -- re-run the workflow once capacity returns.

## Job order is the dispatch order

GitHub starts a run's jobs as runners become available, and the order they are written in is the
order they are offered, so a file's job order is its scheduling order. Both the caller and every
reusable workflow therefore list their jobs by measured wall time, shortest first, and the caller
also offers the reusable workflows in that order -- `changes` first, because it decides what the
rest run, and `ci-required` last, because it has to read every verdict before it answers. The
comment above `jobs:` in each file names the run the order was taken from; re-measure when a leg
changes enough to move, from the table `ci-required` already writes (`ci-metrics.json`), or:

```bash
gh api "repos/<owner>/<repo>/actions/runs/<run-id>/jobs?per_page=100" \
  --jq '.jobs[] | [.name, .started_at, .completed_at] | @tsv'
```

A matrix is one job block with several legs, so its position is a compromise: the legs inside it
run in the order listed, and `ci-linux.yml` spells the matrix out for that reason instead of
letting it be derived.

The macOS leg runs on `macos-26`. Apple did not label a 16, so `macos-16` does not exist; macOS 26
became the arm64 standard runner in February 2026, and `macos-15` was observed cancelling while
its job waited for a hosted runner.

## Re-running one slow leg

A job inside a reusable workflow has no entry point of its own: GitHub can re-run failed jobs,
but only inside the run that owns them, so a red Cygwin backend used to mean re-running the
MSVC and MinGW legs beside it, or nothing at all. The legs that are slow and self-contained
therefore live in workflows that also accept `workflow_dispatch`:

```bash
# one Cygwin backend, from the branch under test
gh workflow run ci-cygwin.yml --ref <branch> -f backend=iocp

# the soak gate at a shorter budget, instead of waiting for the night
gh workflow run soak.yml --ref <branch> -f minutes=3
```

`backend` is `all`, `poll`, `winpoll` or `iocp`. `all` is what the pull-request path passes
through `ci.yml`, so the dispatch form runs a subset of the same legs and not a different
build. The run that comes back is independent of the pull-request run: it can be re-run,
cancelled or ignored without touching the gate that has to stay green.

A dispatched run is not a substitute for the gate. `ci-required` reads the pull-request run, so
a fix still has to reach it; the dispatch exists to shorten the loop between "one backend is
red" and "I know why", not to replace the verdict.

A failed job inside a run can also be retried without re-running the workflow and without spending
the legs that already passed:

```bash
gh run rerun <run-id> --failed        # attempt 2: only the jobs that failed
gh run view <run-id> --json attempt   # which attempt a log belongs to
```

Both attempts survive, and that is what makes the form useful for a flaky leg: attempt 1 keeps the
assertion text that names the case, attempt 2 says whether the same input fails again, and the run
id plus the attempt is the record of both. A retry that passes does not erase the failure it was
retrying -- it sits beside it.

## Requesting the full CI

Add the `ci:full` label to a pull request, push to `main`, use
`workflow_dispatch`, or wait for the nightly schedule. Do not use `paths-ignore` to
hide a required check: `ci-required` must always report on a pull request.