#!/usr/bin/env python3
"""Verify that every relative markdown link resolves and every anchor exists.

The docs tier is the front door of this project: a broken cross-page link turns
a reader away with no error to report. This gate walks every tracked ``*.md``
file, resolves relative link and image targets on disk, and checks that a
``#fragment`` names a heading in the destination page using GitHub's slug rules.

Only relative targets are checked -- absolute URLs are somebody else's uptime.
Text inside fenced blocks and inline code spans is skipped, so a sample command
or a snippet showing broken markdown cannot fail the gate. Run it with no
arguments from anywhere inside the repository, or pass explicit paths to check
a subset.

Exit status is 0 when everything resolves, 1 when something does not, so it can
run unchanged in CI and in a pre-commit hook.
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path
from urllib.parse import unquote

# Inline images and links, with an optional title: [text](target "title").
INLINE = re.compile(r"!?\[[^\]]*\]\(\s*<?([^)\s<>]+)>?(?:\s+(?:\"[^\"]*\"|'[^']*'))?\s*\)")
# Reference definitions: [label]: target "title".
DEFINITION = re.compile(r"^ {0,3}\[[^\]]+\]:\s*<?([^\s<>]+)>?")
HEADING = re.compile(r"^ {0,3}(#{1,6})\s+(.*?)\s*#*\s*$")
FENCE = re.compile(r"^\s*(```+|~~~+)")
CODE_SPAN = re.compile(r"`[^`\n]*`")
LINK_TEXT = re.compile(r"!?\[([^\]]*)\]\([^)]*\)")
EMPHASIS = re.compile(r"(\*\*|__|[*_])")

SCHEME = re.compile(r"^[a-zA-Z][a-zA-Z0-9+.\-]*:")


def prose_lines(text: str) -> list[tuple[int, str]]:
    """Numbered lines with fenced blocks blanked and code spans removed."""
    out: list[tuple[int, str]] = []
    fence: str | None = None
    for number, line in enumerate(text.split("\n"), 1):
        match = FENCE.match(line)
        if fence is None:
            if match:
                fence = match.group(1)[0] * 3
                continue
            out.append((number, CODE_SPAN.sub("", line)))
        elif match and line.strip().startswith(fence):
            fence = None
    return out


def slugify(heading: str) -> str:
    """Approximate GitHub's anchor slug for a heading line."""
    text = LINK_TEXT.sub(r"\1", heading)
    text = text.replace("`", "")
    text = EMPHASIS.sub("", text)
    text = text.strip().lower()
    kept = [char for char in text if char.isalnum() or char in " -_"]
    return "".join(kept).replace(" ", "-")


def anchors(path: Path) -> set[str]:
    """Every anchor a page publishes, including GitHub's duplicate suffixes."""
    seen: dict[str, int] = {}
    out: set[str] = set()
    for _, line in prose_lines(path.read_text(encoding="utf-8", errors="replace")):
        match = HEADING.match(line)
        if not match:
            continue
        slug = slugify(match.group(2))
        if not slug:
            continue
        count = seen.get(slug, 0)
        seen[slug] = count + 1
        out.add(slug if count == 0 else f"{slug}-{count}")
    return out


def tracked_markdown(root: Path) -> list[Path]:
    """Tracked markdown only: a build tree's leftovers must not fail the gate."""
    try:
        listed = subprocess.run(
            ["git", "ls-files", "-z", "--", "*.md"],
            cwd=root,
            check=True,
            capture_output=True,
        ).stdout.decode("utf-8")
    except (OSError, subprocess.CalledProcessError):
        return sorted(root.rglob("*.md"))
    return sorted(root / name for name in listed.split("\0") if name)


def check(root: Path, files: list[Path]) -> list[str]:
    problems: list[str] = []
    cache: dict[Path, set[str]] = {}

    for path in files:
        text = path.read_text(encoding="utf-8", errors="replace")
        for number, line in prose_lines(text):
            targets = INLINE.findall(line)
            definition = DEFINITION.match(line)
            if definition:
                targets.append(definition.group(1))
            for raw in targets:
                if not raw or raw == "#":
                    continue
                if SCHEME.match(raw) or raw.startswith("//"):
                    continue
                target = unquote(raw)
                location = f"{path.relative_to(root)}:{number}"
                page, _, fragment = target.partition("#")
                destination = path if not page else (path.parent / page)
                if page and not destination.exists():
                    problems.append(f"{location} missing target: {raw}")
                    continue
                if not fragment or destination.suffix.lower() != ".md":
                    continue
                if destination not in cache:
                    cache[destination] = anchors(destination)
                if fragment not in cache[destination]:
                    problems.append(f"{location} missing anchor: {raw}")
    return problems


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("paths", nargs="*", help="markdown files to check (default: every tracked one)")
    parser.add_argument("--root", default=Path(__file__).resolve().parent.parent, type=Path)
    args = parser.parse_args(argv)

    root = args.root.resolve()
    files = [Path(item).resolve() if Path(item).is_absolute() else (root / item) for item in args.paths]
    files = [item for item in (files or tracked_markdown(root)) if item.suffix.lower() == ".md"]
    if not files:
        print("no markdown files to check")
        return 0

    problems = check(root, files)
    if problems:
        print(f"{len(problems)} broken link(s) across {len(files)} page(s):")
        for problem in problems:
            print(f"  {problem}")
        return 1
    print(f"docs links: {len(files)} page(s), every relative target and anchor resolves")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))