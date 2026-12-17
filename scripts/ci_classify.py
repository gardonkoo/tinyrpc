#!/usr/bin/env python3
"""Classify a pull request change for the tiered GitHub Actions pipeline.

The classifier is deliberately pessimistic: a failed diff, an empty diff, or a
path outside the known layout asks for the full tier, never for a smaller one.
Output is written as GitHub Actions step outputs, one ``key=value`` per line.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

KNOWN_PREFIXES = (
    ".github/",
    "bench/",
    "cmake/",
    "docs/",
    "examples/",
    "fuzz/",
    "include/",
    "packaging/",
    "scripts/",
    "src/",
    "tests/",
    "vcpkg/",
)
KNOWN_ROOT = {
    ".clang-format",
    ".clang-tidy",
    ".gitattributes",
    ".gitignore",
    "CHANGELOG.md",
    "CMakeLists.txt",
    "LICENSE",
    "README.md",
    "THIRD_PARTY_NOTICES.md",
    "conanfile.py",
    "proj.rules",
    "vcpkg.json",
}

DOC_SUFFIXES = (".md",)


def is_doc(path: str) -> bool:
    return (
        path.startswith("docs/")
        or path in {"LICENSE", "THIRD_PARTY_NOTICES.md"}
        or path.endswith(DOC_SUFFIXES)
    )


def known(path: str) -> bool:
    return (
        path in KNOWN_ROOT
        or path.endswith(DOC_SUFFIXES)
        or any(path.startswith(prefix) for prefix in KNOWN_PREFIXES)
    )


def all_true() -> dict[str, str]:
    return {
        "tier": "full",
        "code": "true",
        "docs": "false",
        "core_net": "true",
        "http_grpc": "true",
        "packaging": "true",
        "ci": "true",
        "tls_compress": "true",
        "windows": "true",
    }


def classify(event: str, full_label: bool, diff_failed: bool, files: list[str]) -> dict[str, str]:
    if event != "pull_request":
        return all_true()
    if full_label or diff_failed or not files:
        return all_true()
    if all(is_doc(path) for path in files):
        return {
            "tier": "pr",
            "code": "false",
            "docs": "true",
            "core_net": "false",
            "http_grpc": "false",
            "packaging": "false",
            "ci": "false",
            "tls_compress": "false",
            "windows": "false",
        }
    if any(not known(path) for path in files):
        return all_true()

    def any_path(predicate) -> bool:
        return any(predicate(path) for path in files)

    def lower(path: str) -> str:
        return path.lower()

    ci = any_path(
        lambda path: path.startswith((".github/", "scripts/", "cmake/"))
        or path in {"proj.rules", "CMakeLists.txt", ".clang-format", ".clang-tidy"}
    )
    packaging = any_path(
        lambda path: path in {"CMakeLists.txt", "conanfile.py", "vcpkg.json"}
        or path.startswith(("cmake/", "conanfile", "vcpkg/", "packaging/", "scripts/check_"))
    )
    tls_compress = any_path(
        lambda path: path.startswith(("cmake/", "CMakeLists"))
        or any(
            token in lower(path)
            for token in ("tls", "ssl", "crypto", "compress", "zlib", "zstd", "lz4")
        )
    )
    http_grpc = any_path(
        lambda path: any(
            token in lower(path)
            for token in (
                "http",
                "grpc",
                "h2",
                "protocol",
                "codec",
                "rpc",
                "frame",
                "connection",
                "server",
                "client",
                "admin",
                "stream",
            )
        )
    )
    core_net = any_path(
        lambda path: path.startswith(("include/", "src/", "tests/", "bench/", "cmake/"))
        or path in {"CMakeLists.txt", "conanfile.py", "vcpkg.json"}
    )
    windows = any_path(
        lambda path: path.startswith(("cmake/", "CMakeLists"))
        or any(token in lower(path) for token in ("win", "cygwin", "iocp", "winsock", "platform"))
        or path.endswith("ci-windows.yml")
    )
    # CI or build-system changes are the place where a subtle matrix change can
    # hide; they take the full tier rather than the representative PR set.
    tier = "full" if ci else "pr"
    return {
        "tier": tier,
        "code": "true",
        "docs": "false",
        "core_net": str(core_net).lower(),
        "http_grpc": str(http_grpc).lower(),
        "packaging": str(packaging).lower(),
        "ci": str(ci).lower(),
        "tls_compress": str(tls_compress).lower(),
        "windows": str(windows).lower(),
    }


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--event", required=True)
    parser.add_argument("--full-label", default="false")
    parser.add_argument("--diff-failed", action="store_true")
    parser.add_argument("--changed-file", help="file with one changed path per line")
    args = parser.parse_args(argv)

    if args.changed_file:
        raw = Path(args.changed_file).read_text(encoding="utf-8")
    else:
        raw = sys.stdin.read()
    files = [line.strip() for line in raw.splitlines() if line.strip()]
    outputs = classify(
        args.event,
        args.full_label.lower() == "true",
        args.diff_failed,
        files,
    )
    for key, value in outputs.items():
        print(f"{key}={value}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))