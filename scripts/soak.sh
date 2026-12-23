#!/usr/bin/env bash
# Repeated run of the unit suite with a resource watch: the gate asks whether a change is
# correct, this asks whether it stays correct and stays the same size while it runs.
#
# One pass of the suite is a few hundred cases over real sockets and reactors, and most of the
# leaks worth finding are per-connection or per-attempt: a file descriptor that is kept, a
# buffer that is never released, a node that is retained forever. None of those show in a single
# pass, and all of them show as a line that climbs when the pass is repeated and the resident
# set and the open descriptor count are sampled while it runs.
#
# Usage:
#   scripts/soak.sh [--minutes 10] [--sample 5] [--filter <gtest filter>] [--binary <path>]
#                   [--out <dir>]
#
# Exit status: 0 when every pass passed and neither the resident set nor the descriptor count
# grew beyond the limits below, 1 when a pass failed or growth cleared them, 2 for a usage or
# toolchain problem, and 130 when a signal stopped the run -- the growth table is written in that
# case too, because "interrupted after 12 passes" and "grew" have to be told apart.
set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

MINUTES=10
SAMPLE_SECONDS=5
FILTER=""
BINARY=""
OUT="${PROJECT_DIR}/soak-report"

# What counts as growth. The resident set is compared between the beginning and the end of the
# run and has to clear both a relative and an absolute bar, because a small process can double
# for reasons that have nothing to do with a leak, and a large one can leak a megabyte per pass
# without ever doubling. The descriptor bar is absolute: a leak there is one per connection or
# none at all, never a percentage.
MAX_RSS_GROWTH_PERCENT=25
MAX_RSS_GROWTH_KB=$((32 * 1024))
MAX_FD_GROWTH=8

while [ $# -gt 0 ]; do
    case "$1" in
        --minutes) MINUTES="${2:?--minutes needs a number}"; shift 2 ;;
        --sample) SAMPLE_SECONDS="${2:?--sample needs a number}"; shift 2 ;;
        --filter) FILTER="${2:?--filter needs a filter}"; shift 2 ;;
        --binary) BINARY="${2:?--binary needs a path}"; shift 2 ;;
        --out) OUT="${2:?--out needs a directory}"; shift 2 ;;
        -*) echo "unknown option: $1" >&2; exit 2 ;;
        *) echo "unexpected argument: $1" >&2; exit 2 ;;
    esac
done

case "${MINUTES}" in
    ''|*[!0-9]*) echo "--minutes must be a whole number of minutes" >&2; exit 2 ;;
esac
if [ "${MINUTES}" -lt 1 ]; then
    echo "--minutes must be at least 1" >&2
    exit 2
fi

if [ -z "${BINARY}" ]; then
    for candidate in "${PROJECT_DIR}"/build/*/release/tests/tinyrpc_tests; do
        if [ -x "${candidate}" ]; then
            BINARY="${candidate}"
            break
        fi
    done
fi
if [ -z "${BINARY}" ] || [ ! -x "${BINARY}" ]; then
    echo "no test binary found; build one with scripts/build.sh release or pass --binary" >&2
    exit 2
fi

mkdir -p "${OUT}"
SAMPLES="${OUT}/samples.csv"
echo "elapsed_s,pass,rss_kb,open_fds" > "${SAMPLES}"

# The table is produced from whatever samples exist, and from one place, so a run that is cut
# short still says what it saw instead of leaving the caller with a bare exit code. That matters
# because the two outcomes need different answers: "no growth in ten minutes" is a pass, "the
# harness ran out of time" is not, and only the table separates them.
write_summary() {
    python3 - "${SAMPLES}" "${OUT}/summary.md" "${MAX_RSS_GROWTH_PERCENT}" \
        "${MAX_RSS_GROWTH_KB}" "${MAX_FD_GROWTH}" <<'PY'
import statistics
import sys

samples_path, summary_path, max_percent, max_kb, max_fds = sys.argv[1:6]
max_percent = float(max_percent)
max_kb = int(max_kb)
max_fds = int(max_fds)

rows = []
with open(samples_path, encoding="utf-8") as handle:
    header = handle.readline()
    for line in handle:
        parts = line.strip().split(",")
        if len(parts) != 4:
            continue
        rows.append((int(parts[0]), int(parts[1]), int(parts[2]), int(parts[3])))

if len(rows) < 4:
    print(f"soak: only {len(rows)} sample(s), which is too few to judge growth")
    sys.exit(0)

window = max(3, len(rows) // 10)
first_rss = statistics.median(row[2] for row in rows[:window])
last_rss = statistics.median(row[2] for row in rows[-window:])
first_fds = statistics.median(row[3] for row in rows[:window])
last_fds = statistics.median(row[3] for row in rows[-window:])
passes = rows[-1][1]
growth_kb = last_rss - first_rss
growth_percent = (growth_kb / first_rss * 100.0) if first_rss else 0.0
fd_growth = last_fds - first_fds

rss_verdict = "ok"
if growth_kb > max_kb and growth_percent > max_percent:
    rss_verdict = "grew"
fd_verdict = "ok"
if fd_growth > max_fds:
    fd_verdict = "grew"

lines = [
    "| Measure | First window | Last window | Change | Verdict |",
    "| --- | --- | --- | --- | --- |",
    f"| resident set | {first_rss:,.0f} KiB | {last_rss:,.0f} KiB "
    f"| {growth_kb:+,.0f} KiB ({growth_percent:+.1f}%) | {rss_verdict} |",
    f"| open descriptors | {first_fds:,.0f} | {last_fds:,.0f} | {fd_growth:+,.0f} | {fd_verdict} |",
]
table = "\n".join(lines)
print(f"soak: {passes} pass(es), {len(rows)} sample(s)")
print(table)
with open(summary_path, "w", encoding="utf-8") as handle:
    handle.write("### Soak\n\n")
    handle.write(f"{passes} pass(es) of the suite, {len(rows)} samples.\n\n")
    handle.write(table)
    handle.write("\n")

if rss_verdict == "grew" or fd_verdict == "grew":
    print(
        f"soak: growth beyond the limits "
        f"({max_percent:g}% and {max_kb} KiB for the resident set, {max_fds} for descriptors)",
        file=sys.stderr,
    )
    sys.exit(1)
PY
}

start_epoch="$(date +%s)"
deadline=$((start_epoch + MINUTES * 60))
passes=0
pass_seconds=0
pid=""
echo "soak: ${BINARY} for ${MINUTES} minute(s), sampling every ${SAMPLE_SECONDS}s"

# A pass is never cut in half: the suite either finishes or is not started, because a pass killed
# by the budget reports failures that belong to the harness rather than to the tree. The budget
# therefore bounds the *start* of a pass, and the run stays inside it by the length of the last
# one: ten minutes of budget with 35 second passes ends inside ten minutes, not one pass later.
# Overshooting is what made this gate unreadable -- the runner tore the step down one pass past the
# budget, the growth table was never written, and all that survived was an exit code with no
# diagnostic in the log.
on_interrupt() {
    echo "soak: interrupted; writing the growth table from the samples taken so far" >&2
    if [ -n "${pid}" ] && kill -0 "${pid}" 2>/dev/null; then
        kill "${pid}" 2>/dev/null || true
        wait "${pid}" 2>/dev/null || true
    fi
    write_summary || true
    exit 130
}
trap on_interrupt INT TERM

while [ "$(date +%s)" -lt "${deadline}" ]; do
    if [ "${passes}" -gt 0 ]; then
        remaining=$(( deadline - $(date +%s) ))
        if [ "${remaining}" -lt "${pass_seconds}" ]; then
            echo "soak: ${remaining}s left, which cannot hold another ${pass_seconds}s pass; stopping inside the budget"
            break
        fi
    fi
    passes=$((passes + 1))
    started="$(date +%s)"
    log="${OUT}/pass-${passes}.log"
    # The filter is empty by default, which runs everything; an empty --gtest_filter is not the
    # same as no filter at all, so the flag is only added when there is something to add.
    if [ -n "${FILTER}" ]; then
        "${BINARY}" --gtest_color=no --gtest_filter="${FILTER}" > "${log}" 2>&1 &
    else
        "${BINARY}" --gtest_color=no > "${log}" 2>&1 &
    fi
    pid=$!
    while kill -0 "${pid}" 2>/dev/null; do
        now="$(date +%s)"
        # /proc is the only place a Linux process reports its own footprint, and this
        # script is Linux-only for the same reason the reactor is.
        rss_kb="$(awk '/^VmRSS:/ {print $2}' "/proc/${pid}/status" 2>/dev/null || echo 0)"
        # The pass can end between the `kill -0` probe above and this read. `ls` then fails on a
        # directory that is already gone, and under `pipefail` that failure becomes this script's
        # own exit status: the run stops with code 2 and no diagnostic, which reads exactly like a
        # usage error. A missing directory means the descriptors are gone, which is a zero.
        open_fds="$(ls "/proc/${pid}/fd" 2>/dev/null | wc -l || true)"
        echo "$((now - start_epoch)),${passes},${rss_kb:-0},${open_fds}" >> "${SAMPLES}"
        sleep "${SAMPLE_SECONDS}"
    done
    if ! wait "${pid}"; then
        echo "soak: pass ${passes} failed; last lines of ${log}" >&2
        tail -n 40 "${log}" >&2
        exit 1
    fi
    echo "soak: pass ${passes} passed after $(( $(date +%s) - start_epoch ))s"
    pass_seconds=$(( $(date +%s) - started ))
done
pid=""

write_summary
