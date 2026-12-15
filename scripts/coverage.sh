#!/usr/bin/env bash
# Build the test suite with coverage instrumentation, run it and report which lines
# of the public headers it reached.
#
# Coverage is measured on the library, not on the tests: the filter keeps the public
# headers and the units that carry their bodies, and the tests are the instrument, not
# the subject. `src/config/` is here because a body that moved out of a header is still
# the library's code: leaving it out would make moving one improve the number by
# forgetting it, which is the opposite of what a coverage floor is for. The list grows
# with the compiled core.
#
# Data is collected per test process, so `ctest` runs one binary per file and gcovr
# merges the .gcda files afterwards.
#
# Two floors are enforced, both percentages of executable lines:
#   MIN_COVERAGE       the whole library together (90)
#   MIN_FILE_COVERAGE  every file on its own (off until the laggards catch up)
# The report always lists the files with the most uncovered lines, because that
# list is the work queue: a floor nobody can see the distance to is just a red X.
#
# The build type stays Debug, deliberately. Coverage is counted over executable
# lines, and -O2 inlines and folds enough of a header-only library that the measured
# set itself changes; the last Debug measurement was 90.37% against a 90 floor, so
# switching the codegen today would fail the gate for a reason that has nothing to do
# with the tests. RelWithDebInfo (with asserts left live, so `-DNDEBUG` is not added)
# is the right target once the floor has headroom to spare.
#
# Environment:
#   BUILD_DIR          build tree to use (default: build/gcc/coverage)
#   MIN_COVERAGE       library-wide floor (default: 90)
#   MIN_FILE_COVERAGE  per-file floor (default: 0, off)
set -eu

cd "$(dirname "${BASH_SOURCE[0]}")/.." || exit 2

BUILD_DIR="${BUILD_DIR:-build/gcc/coverage}"
MIN_COVERAGE="${MIN_COVERAGE:-90}"
MIN_FILE_COVERAGE="${MIN_FILE_COVERAGE:-0}"

cmake -S . -B "${BUILD_DIR}" \
    -DCMAKE_BUILD_TYPE=Debug \
    -DTINYRPC_BUILD_TESTS=ON \
    -DTINYRPC_CXX_COMPILER=gcc \
    -DTINYRPC_ENABLE_COVERAGE=ON >/dev/null
cmake --build "${BUILD_DIR}" -j "$(nproc)" >/dev/null
ctest --test-dir "${BUILD_DIR}" --output-on-failure --parallel "$(nproc)"

# GCC's gcov occasionally writes a negative branch count (gcc bug 68080). gcovr
# treats that as a parse error and exits; the counts are still usable, so the line
# is downgraded to a warning instead of failing the gate on a tool bug.
gcovr --root . \
    --filter '(include/tinyrpc/|src/config/)' \
    --exclude '.*_test\.cpp' \
    --gcov-ignore-parse-errors negative_hits.warn_once_per_file \
    --print-summary \
    --txt "${BUILD_DIR}/coverage.txt" \
    --json-summary "${BUILD_DIR}/coverage-summary.json" \
    --xml "${BUILD_DIR}/coverage.xml"

status=0
python3 - "${BUILD_DIR}/coverage-summary.json" "${MIN_COVERAGE}" "${MIN_FILE_COVERAGE}" <<'PY' || status=$?
import json
import sys


def line_counts(entry):
    """(covered, total) for one file, across gcovr JSON schema versions."""
    summary = entry.get("line_summary")
    if summary is not None:
        return summary["covered"], summary["total"]
    return entry["line_covered"], entry["line_total"]


path, min_all, min_file = sys.argv[1], float(sys.argv[2]), float(sys.argv[3])
data = json.load(open(path, encoding="utf-8"))

rows = []
for entry in data["files"]:
    covered, total = line_counts(entry)
    if total:
        rows.append((100.0 * covered / total, covered, total, entry["filename"]))
rows.sort()

covered = sum(row[1] for row in rows)
total = sum(row[2] for row in rows)
overall = 100.0 * covered / total if total else 0.0

print(f"coverage: {len(rows)} files, {covered}/{total} lines, {overall:.2f}% overall")
if min_all > 0 and overall + 1e-9 < min_all:
    short = min_all - overall
    print(f"coverage: {short:.2f} points short of the {min_all:g}% floor,"
          f" about {round(short / 100.0 * total)} lines")

print("coverage: most uncovered lines first")
for percent, hit, count, name in sorted(rows, key=lambda row: row[2] - row[1], reverse=True)[:20]:
    print(f"  {percent:6.2f}%  uncovered {count - hit:5d} of {count:<5d} {name}")

failed = False
if min_all > 0 and overall + 1e-9 < min_all:
    failed = True
if min_file > 0:
    below = [row for row in rows if row[0] + 1e-9 < min_file]
    if below:
        print(f"coverage: {len(below)} file(s) below the {min_file:g}% per-file floor")
        failed = True
sys.exit(1 if failed else 0)
PY

if [ "${status}" -ne 0 ]; then
    echo "coverage: below the floor" >&2
    exit 1
fi
