#!/usr/bin/env python3
"""Decide which translation units a change reaches.

Both narrowed gates -- clang-tidy and include-what-you-use -- analyse one
translation unit at a time and both have to answer the same question: given what
this branch touched, which of the units in the compile database can possibly say
something new? The answer is computed here rather than in each driver, because a
narrowed pass that misses a unit reports a vacuous pass, and two copies of the
walk would drift apart while both looked correct.

The units come from the compile database, so the answer is about what this tree
actually builds and never about a guess from the directory layout. Each unit is
kept when its own source changed, when a header it includes changed, or when it
reaches a changed header through another header: the tree is walked as the
include graph it is, in both the public (`tinyrpc/x.hpp` lives at
`include/tinyrpc/x.hpp`) and the bare (`"helper.hpp"` next to its includer)
spelling, so moving an implementation into a new nested header does not hide its
includers.

Some changes re-aim every unit at once: the build definition, the check set, the
drivers themselves, and the IDL documents, whose fixtures are generated headers
no include in the tree names. Those ask the caller to run the full pass, which is
also what every push to main does -- the narrowed pass narrows the work, never
the coverage it stands for.

Usage:
    scripts/changed_tus.py --base HEAD --database build/gcc/tidy/compile_commands.json
    scripts/changed_tus.py --base "$SHA" --database "$DB" --commands-out cmds.bin

Exit status:
    0   the units printed on stdout are the whole of this pass (possibly none)
    10  the change re-aims every unit; the caller runs the full pass
    11  nothing changed that any unit could see; the caller has nothing to do
    2   the question could not be answered (bad ref, missing database, dirty
        index that git could not read); the caller runs the full pass, which is
        slower and therefore safe
"""

import argparse
import json
import os
import shlex
import subprocess
import sys

# A change to any of these re-aims every translation unit: the build definition
# changes what is compiled, the check set changes what a finding means, the IDL
# documents generate headers nothing in the tree includes by path.
REAIM_PATTERNS = (
    ".clang-tidy",
    "CMakeLists.txt",
    "scripts/",
    "tests/CMakeLists.txt",
)

# Only the CMake scripts under cmake/ reach a compile command. cmake/headers.txt is the
# list of public and internal headers the install rules and scripts/check_version.sh
# read: no compile step opens it, so adding a header to it re-aims nothing. Treating it
# as a build definition made every new public header run the whole tree through IWYU and
# clang-tidy, which reported lint debt from files that have nothing to do with the
# change -- the coverage the header itself needs comes from the include graph, because a
# public header enters the umbrella and the umbrella's includers are in the changed set.
CMAKE_SCRIPT_SUFFIXES = (".cmake",)

SOURCE_SUFFIXES = (".hpp", ".h", ".cpp", ".cc", ".cxx", ".ipp", ".inc")


def git(root, *args):
    return subprocess.run(
        ["git", "-C", root, *args],
        check=False,
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
    )


def touched_paths(root, base):
    """Every path this branch changes, against `base` and in the working tree."""
    resolved = git(root, "rev-parse", "--verify", "--quiet", f"{base}^{{commit}}")
    if resolved.returncode != 0:
        return None
    base_commit = resolved.stdout.strip()
    paths = set()
    diffed = git(root, "diff", "--name-only", base_commit)
    if diffed.returncode != 0:
        return None
    paths.update(line for line in diffed.stdout.splitlines() if line)
    # Staged and unstaged edits, plus untracked files: the edit-compile loop runs
    # this against HEAD, where the changed file is often not committed yet.
    status = git(root, "status", "--porcelain")
    if status.returncode != 0:
        return None
    for line in status.stdout.splitlines():
        entry = line[3:].strip()
        if not entry:
            continue
        # A rename reports "old -> new"; the new path is the one that exists.
        paths.add(entry.split(" -> ")[-1])
    return paths


def reaims_everything(path):
    if path.endswith(".idl"):
        return True
    if path.startswith("cmake/") and path.endswith(CMAKE_SCRIPT_SUFFIXES):
        return True
    return any(path == pattern or path.startswith(pattern) for pattern in REAIM_PATTERNS)


def includes_of(path):
    """The quoted includes of one file, in the spelling its includer would use."""
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as source:
            text = source.read()
    except OSError:
        return ()
    names = []
    for line in text.splitlines():
        stripped = line.lstrip()
        if not stripped.startswith("#include"):
            continue
        rest = stripped[len("#include"):].lstrip()
        if not rest.startswith('"'):
            continue
        closing = rest.find('"', 1)
        if closing > 0:
            names.append(rest[1:closing])
    return names


def graph_files(root):
    """Every tracked source and header: the nodes of the include graph."""
    listed = git(root, "ls-files", "-z")
    if listed.returncode != 0:
        return []
    files = []
    for entry in listed.stdout.split("\0"):
        if not entry or not entry.endswith(SOURCE_SUFFIXES):
            continue
        files.append(entry)
    return files


def read_database(database):
    """The project's own units, as (absolute path, replayable command).

    A compile database records relative paths and object directories, which only
    resolve inside the entry's own directory, so the command carries a `cd` to it.
    Replaying it anywhere else writes objects to the wrong tree or, as happened
    first, to a path that does not exist.
    """
    try:
        with open(database, "r", encoding="utf-8") as handle:
            entries = json.load(handle)
    except (OSError, ValueError):
        return None
    units = []
    for entry in entries:
        directory = entry.get("directory", "")
        path = entry.get("file", "")
        command = entry.get("command", "")
        if not path or "_deps" in path:
            continue
        absolute = path if os.path.isabs(path) else os.path.join(directory, path)
        if directory:
            command = "cd " + shlex.quote(directory) + " && " + command
        units.append((os.path.normpath(absolute), command))
    return units


def select(units, files, touched, root):
    """The units this change reaches, walked through the include graph."""
    by_name = {}
    for path in files:
        relative = os.path.relpath(path, root).replace(os.sep, "/")
        by_name.setdefault(os.path.basename(relative), []).append(relative)

    dirty = set(touched)
    edges = {}
    nodes = {os.path.relpath(path, root).replace(os.sep, "/") for path in files}
    nodes.update(os.path.relpath(path, root).replace(os.sep, "/") for path, _ in units)
    for node in nodes:
        names = includes_of(os.path.join(root, node))
        resolved = set()
        for name in names:
            if name in nodes:
                resolved.add(name)
                continue
            for candidate in by_name.get(os.path.basename(name), ()):
                if candidate == name or candidate.endswith("/" + name):
                    resolved.add(candidate)
        edges[node] = resolved

    changed = True
    while changed:
        changed = False
        for node, resolved in edges.items():
            if node in dirty:
                continue
            if resolved & dirty:
                dirty.add(node)
                changed = True

    picked = []
    for absolute, command in units:
        relative = os.path.relpath(absolute, root).replace(os.sep, "/")
        if relative in dirty:
            picked.append((absolute, command))
    return picked


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", default="HEAD", help="commit to measure against")
    parser.add_argument("--database", required=True, help="compile_commands.json")
    parser.add_argument("--root", default=".", help="repository root")
    parser.add_argument("--commands-out", default="", help="write each unit's command here")
    options = parser.parse_args()

    root = os.path.abspath(options.root)
    touched = touched_paths(root, options.base)
    if touched is None:
        print(f"changed-tus: cannot measure against {options.base}", file=sys.stderr)
        return 2
    if not touched:
        print("changed-tus: no path changed", file=sys.stderr)
        return 11
    for path in sorted(touched):
        if reaims_everything(path):
            print(f"changed-tus: {path} re-aims every translation unit", file=sys.stderr)
            return 10

    units = read_database(options.database)
    if not units:
        print(f"changed-tus: no translation units in {options.database}", file=sys.stderr)
        return 2

    picked = select(units, graph_files(root), touched, root)
    print(f"changed-tus: {len(picked)} of {len(units)} translation unit(s) reach "
          f"{len(touched)} changed path(s)", file=sys.stderr)
    if not picked:
        return 11
    if options.commands_out:
        with open(options.commands_out, "w", encoding="utf-8") as out:
            for absolute, command in picked:
                out.write(absolute + "\0" + command + "\0")
    for absolute, _ in picked:
        print(absolute)
    return 0


if __name__ == "__main__":
    sys.exit(main())
