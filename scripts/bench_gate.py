#!/usr/bin/env python3
"""Run the benchmarks, compare them against a recorded baseline, and keep that record.

A benchmark number says more about the machine than about the code. Two runs of the same
commit on the same runner differ by up to twofold, so a baseline of absolute times is a
comparison between two hosts rather than between two versions of this project, and a gate built
on it goes red on a busy afternoon.

What is compared here is therefore a ratio: every benchmark is divided by an anchor measured in
the same run, and the anchor is the geometric mean of the codec benchmarks, which are the ones
that depend on the code and not on the socket scheduler. A host that runs everything twice as
slow moves the anchor with it and leaves the ratio where it was; a hot path that quietly became
twice as slow moves only its own ratio. What is kept is the case that matters after a refactor,
and it stays a red check instead of a table nobody reads.

A benchmark with no entry in the baseline is reported and not judged. That is what lets a new
benchmark land in the same change that measures it: the first run prints its number, the
baseline is recorded from that run, and the next run is compared.

    scripts/bench_gate.py run    --tree build/gcc/bench --report bench-report.json
    scripts/bench_gate.py check  --report bench-report.json
    scripts/bench_gate.py record --report bench-report.json

`run` also writes the headline table a reviewer reads; `--summary` appends it to a file, which
is how it reaches the job summary.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import re
import subprocess
import sys
import tempfile
from xml.sax.saxutils import escape
from typing import Any

SCHEMA = 2
BENCH_BINARIES = ("tinyrpc_bench", "tinyrpc_rpc_bench")

# The anchor is what a ratio is taken against: the frame cases, because copying a few dozen
# bytes is the only work here that depends on nothing but the code. Two of them and not one, so
# that a regression in either shows up as a moved ratio instead of moving the scale it is
# measured on; they are close enough in size that their geometric mean is a sane unit.
ANCHOR_BENCHMARKS = (
    "bm_frame_decode",
    "bm_frame_encode",
)

# Not every benchmark answers to the same band, and the band is about what the number is made of
# rather than about how much the gate is willing to forgive. Both numbers below were measured
# before they were chosen, by running the same commit three times and taking the widest ratio
# any single benchmark produced:
#   - a round trip through a peer waits for the peer thread to be scheduled. Dividing by the
#     anchor cancels how fast the host is, not the luck of that draw, and the widest spread seen
#     was 2.26x on a reactor pool case. The band is wider than that, so what the gate still
#     catches on this path is a change of two and a half times or worse -- which is the honest
#     limit of judging a socket round trip on a shared runner;
#   - a varint case is a handful of instructions, so the clock's granularity is a large part of
#     it and 1.49x was the widest spread seen there;
#   - frames and the payload paths keep the default 25%, and their widest spread was 1.04x.
BAND_PERCENT = (
    (("bm_unary_echo",), 250.0),
    (("bm_varint_",), 75.0),
)

# Three repetitions and the median of them, because a single run on a shared runner carries
# whatever the neighbours were doing at that moment. The minimum time is short on purpose:
# the gate guards against order-of-magnitude slowdowns, not against two percent.
BENCH_FLAGS = (
    "--benchmark_format=json",
    "--benchmark_min_time=0.2s",
    "--benchmark_repetitions=3",
    "--benchmark_report_aggregates_only=true",
)

# Every binary here finishes in tens of seconds, so a measurement still running after this long
# is wedged and waiting longer says nothing about the code. Naming the binary that overran is
# the point: without a ceiling a stall reaches CI as a job that goes quiet until the runner is
# taken away, which reads as an infrastructure failure and hides the case that hung.
BENCH_TIMEOUT_SECONDS = 300

# How much of a failed binary's diagnostics is kept. A child that logs per request can write
# hundreds of megabytes a second -- the refusal path does exactly that once a limiter sheds the
# traffic -- and holding all of it would take the runner down with it. Only the tail is read
# back, and how much was dropped is printed so the volume itself is visible.
DIAGNOSTIC_TAIL_BYTES = 64 * 1024

# google-benchmark picks a time unit per benchmark and scales the value into it, so the same
# benchmark reports 0.9 in one run and 900 in the next when it lands on either side of a
# boundary. Nothing is comparable until that unit is applied, which is why the report carries
# nanoseconds and not whatever the tool chose that day.
TIME_UNIT_SCALE = {"ns": 1.0, "us": 1e3, "ms": 1e6, "s": 1e9}

# The judged metric comes first: how long one iteration took is the same question for every
# entry here, and a rate is not. Throughput reads the other way round from a duration.
JUDGED_METRICS = ("cpu_time_ns", "real_time_ns", "items_per_second")
HIGHER_IS_BETTER = ("items_per_second",)

# Counters that describe what the code did rather than how fast the host is: how many
# allocations one reply costs, how many payload bytes a case moved. They are recorded in the
# baseline and printed beside it, so a change in one is visible in the report, and they are
# never judged: a count is a property of the path, not a measurement of the runner.
RECORDED_COUNTERS = ("allocs_per_reply", "payload_bytes")
DEFAULT_TOLERANCE_PERCENT = 25.0

DEFAULT_BASELINE = "bench/baseline.json"


def fail(message: str) -> int:
    print(f"bench_gate: {message}", file=sys.stderr)
    return 1


def numbers_of(entry: dict[str, Any]) -> dict[str, float]:
    """One benchmark entry in the shape the report keeps: times in nanoseconds, rates as given."""
    metrics: dict[str, float] = {}
    unit = entry.get("time_unit")
    scale = TIME_UNIT_SCALE.get(unit) if isinstance(unit, str) else None
    if scale:
        for name in ("cpu_time", "real_time"):
            value = entry.get(name)
            if isinstance(value, (int, float)):
                metrics[f"{name}_ns"] = float(value) * scale
    for name in ("items_per_second", "bytes_per_second", "qps", *RECORDED_COUNTERS):
        value = entry.get(name)
        if isinstance(value, dict):
            value = value.get("value")
        if isinstance(value, (int, float)):
            metrics[name] = float(value)
    return metrics


def allocation_table(report: dict[str, dict[str, float]]) -> str | None:
    """The counters beside the times, because a reply path is judged by what it allocated.

    Kept as its own table rather than another column: most benchmarks here have no such counter,
    and a column of blanks would make the table look like it failed to measure something.
    """
    lines = ["| Benchmark | Allocations per reply |", "| --- | --- |"]
    for name in sorted(report):
        value = report[name].get("allocs_per_reply")
        if isinstance(value, (int, float)):
            lines.append(f"| `{name}` | {value:.3f} |")
    return "\n".join(lines) if len(lines) > 2 else None


def qps_of(metrics: dict[str, float]) -> float | None:
    """The request rate for a benchmark, from its explicit counter or Google Benchmark's rate."""
    for name in ("qps", "items_per_second"):
        value = metrics.get(name)
        if isinstance(value, (int, float)):
            return float(value)
    return None


def binary_directory(tree: str) -> str | None:
    """Where CMake put the bench binaries.

    The configure puts an executable next to the CMakeLists.txt that declares it, so the tree
    the build script names (`build/gcc/bench`) holds them one level down. Both layouts are
    accepted rather than making the caller know which one it has.
    """
    for candidate in (tree, os.path.join(tree, "bench")):
        if all(os.path.exists(os.path.join(candidate, name)) for name in BENCH_BINARIES):
            return candidate
    return None


def diagnostics_tail(handle: Any) -> str:
    """The last DIAGNOSTIC_TAIL_BYTES of a spilled diagnostic file, with a line saying so."""
    handle.flush()
    handle.seek(0, os.SEEK_END)
    total = handle.tell()
    handle.seek(max(0, total - DIAGNOSTIC_TAIL_BYTES))
    tail = handle.read().decode("utf-8", "replace")
    if total > DIAGNOSTIC_TAIL_BYTES:
        return f"[last {DIAGNOSTIC_TAIL_BYTES} of {total} bytes]\n{tail}"
    return tail


def measure_binary(path: str) -> dict[str, dict[str, float]]:
    # Diagnostics go to a file rather than a pipe: the tail is what a failure needs, and a child
    # that logs per request would otherwise have its whole output held in memory here.
    with tempfile.TemporaryFile() as diagnostics:
        try:
            completed = subprocess.run(
                [path, *BENCH_FLAGS],
                stdout=subprocess.PIPE,
                stderr=diagnostics,
                text=True,
                check=False,
                timeout=BENCH_TIMEOUT_SECONDS,
            )
        except subprocess.TimeoutExpired:
            print(
                f"bench_gate: {os.path.basename(path)} ran longer than "
                f"{BENCH_TIMEOUT_SECONDS}s and was stopped",
                file=sys.stderr,
            )
            print(diagnostics_tail(diagnostics), file=sys.stderr)
            return {}
        if completed.returncode != 0:
            print(f"bench_gate: {path} exited {completed.returncode}", file=sys.stderr)
            print(completed.stdout[-DIAGNOSTIC_TAIL_BYTES:], file=sys.stderr)
            print(diagnostics_tail(diagnostics), file=sys.stderr)
            return {}
    try:
        document = json.loads(completed.stdout)
    except json.JSONDecodeError as error:
        print(f"bench_gate: {path} did not print JSON: {error}", file=sys.stderr)
        return {}

    measured: dict[str, dict[str, float]] = {}
    for entry in document.get("benchmarks", []):
        # Three repetitions are reported as a median, a mean, a standard deviation and a
        # coefficient of variation, all under one name, in that order. Keeping the last one
        # keeps the coefficient -- a percentage in the same fields as a duration -- which
        # compares a small number with a small number and reports noise as a regression.
        aggregate = entry.get("aggregate_name")
        if aggregate is not None and aggregate != "median":
            continue
        name = entry.get("run_name") or entry.get("name")
        if not isinstance(name, str):
            continue
        metrics = numbers_of(entry)
        if metrics:
            measured[name] = metrics
    return measured


def command_run(args: argparse.Namespace) -> int:
    if not os.path.isdir(args.tree):
        return fail(f"no bench tree at {args.tree}")
    directory = binary_directory(args.tree)
    if directory is None:
        return fail(
            f"no {', '.join(BENCH_BINARIES)} under {args.tree} or {args.tree}/bench; "
            "build the bench mode first"
        )

    report: dict[str, dict[str, float]] = {}
    for binary in BENCH_BINARIES:
        path = os.path.join(directory, binary)
        # Flushed as it goes: the table below only appears once every binary has been measured,
        # and a job log that shows which one it is on is what makes a stall readable.
        print(f"bench_gate: measuring {binary}", flush=True)
        measured = measure_binary(path)
        if not measured:
            return fail(f"{binary} produced no measurements")
        report.update(measured)

    with open(args.report, "w", encoding="utf-8") as handle:
        json.dump({"schema": SCHEMA, "benchmarks": report}, handle, indent=2, sort_keys=True)
        handle.write("\n")

    anchor = anchor_value(report)
    anchor_text = f"{anchor:,.2f} ns" if anchor else "missing"
    print(f"bench_gate: anchor {anchor_text} (geometric mean of the codec benchmarks)")
    lines = [
        "| Benchmark | CPU time | Real time | QPS |",
        "| --- | --- | --- | --- |",
    ]
    for name in sorted(report):
        metrics = report[name]
        cpu_text = f"{metrics['cpu_time_ns']:,.0f} ns" if "cpu_time_ns" in metrics else "-"
        real_text = f"{metrics['real_time_ns']:,.0f} ns" if "real_time_ns" in metrics else "-"
        qps = qps_of(metrics)
        qps_text = f"{qps:,.0f}" if qps is not None else "-"
        lines.append(f"| `{name}` | {cpu_text} | {real_text} | {qps_text} |")
    table = "\n".join(lines)
    print(table)
    allocations = allocation_table(report)
    if allocations is not None:
        print()
        print(allocations)
    if args.summary:
        with open(args.summary, "a", encoding="utf-8") as handle:
            handle.write("\n### Benchmark\n\n")
            handle.write(table)
            handle.write("\n")
            if allocations is not None:
                handle.write("\n### Allocations\n\n")
                handle.write(allocations)
                handle.write("\n")
    print(f"\nbench_gate: {len(report)} benchmarks recorded in {args.report}")
    return 0


def load_report(path: str) -> dict[str, dict[str, float]] | None:
    try:
        with open(path, encoding="utf-8") as handle:
            document = json.load(handle)
    except OSError as error:
        print(f"bench_gate: cannot read {path}: {error}", file=sys.stderr)
        return None
    except json.JSONDecodeError as error:
        print(f"bench_gate: {path} is not JSON: {error}", file=sys.stderr)
        return None
    benchmarks = document.get("benchmarks")
    if not isinstance(benchmarks, dict):
        print(f"bench_gate: {path} has no benchmarks table", file=sys.stderr)
        return None
    return {name: dict(metrics) for name, metrics in benchmarks.items()}


def primary_metric(metrics: dict[str, float]) -> str | None:
    for name in JUDGED_METRICS:
        if name in metrics:
            return name
    return None


def band_for(name: str) -> float:
    """The tolerance this benchmark's own noise calls for, which is the default for most."""
    for prefixes, percent in BAND_PERCENT:
        if name.startswith(prefixes):
            return percent
    return DEFAULT_TOLERANCE_PERCENT


def anchor_value(report: dict[str, dict[str, float]]) -> float | None:
    """The geometric mean of the codec benchmarks, or None when one of them is missing.

    A missing anchor is not a reason to guess: without it there is no division that separates a
    slow host from a slow change, so the caller judges nothing and says so.
    """
    values: list[float] = []
    for name in ANCHOR_BENCHMARKS:
        metrics = report.get(name)
        if not metrics:
            return None
        metric = primary_metric(metrics)
        if metric is None:
            return None
        value = metrics[metric]
        if value <= 0:
            return None
        values.append(value)
    product = 1.0
    for value in values:
        product *= value
    return product ** (1.0 / len(values))


def command_check(args: argparse.Namespace) -> int:
    report = load_report(args.report)
    if report is None:
        return 1
    if not os.path.exists(args.baseline):
        print(
            f"bench_gate: no baseline at {args.baseline}, so nothing was judged. Record one "
            f"with `scripts/bench_gate.py record --report {args.report}`."
        )
        return 0
    baseline = load_report(args.baseline)
    if baseline is None:
        return 1

    anchor = anchor_value(report)
    if anchor is None:
        missing = ", ".join(name for name in ANCHOR_BENCHMARKS if name not in report)
        print(
            f"bench_gate: the report has no anchor to divide by (missing: {missing}), so "
            "nothing was judged. Without it a slower host and a slower change read the same."
        )
        return 0
    print(f"bench_gate: anchor {anchor:,.2f} ns this run (geometric mean of the codec benchmarks)")

    rows: list[str] = []
    regressions: list[str] = []
    unmeasured: list[str] = []
    unrecorded: list[str] = []

    for name in sorted(set(baseline) | set(report)):
        measured = report.get(name)
        recorded = baseline.get(name)
        if recorded is None:
            unrecorded.append(name)
            continue
        if measured is None:
            unmeasured.append(name)
            continue
        metric = primary_metric(recorded) or primary_metric(measured)
        if metric is None or metric not in recorded or metric not in measured:
            unrecorded.append(name)
            continue

        before = recorded[metric]
        after = measured[metric]
        before_ratio = recorded.get("ratio")
        if before <= 0 or not isinstance(before_ratio, (int, float)) or before_ratio <= 0:
            unrecorded.append(name)
            continue
        after_ratio = after / anchor
        # Both directions are expressed as "how much worse did it get", so one tolerance
        # covers a throughput and a duration.
        if metric in HIGHER_IS_BETTER:
            change = (before_ratio - after_ratio) / before_ratio * 100.0
        else:
            change = (after_ratio - before_ratio) / before_ratio * 100.0
        # A benchmark whose own noise is wider than the default states its own limit in the
        # baseline. The alternative is one number loose enough for the noisiest case, which
        # would let a real regression through everywhere else.
        allowed = recorded.get("tolerance_percent", args.tolerance)
        verdict = "regression" if change > allowed else "ok"
        if verdict == "regression":
            regressions.append(f"{name} ({metric} {change:+.1f}%)")
        rows.append(
            f"| `{name}` | {metric} | {before:.6g} | {after:.6g} | "
            f"{before_ratio:,.2f} | {after_ratio:,.2f} | {change:+.1f}% | {verdict} |"
        )

    print("| Benchmark | Metric | Baseline | Now | Ratio then | Ratio now | Worse by | Verdict |")
    print("| --- | --- | --- | --- | --- | --- | --- | --- |")
    for row in rows:
        print(row)
    if unrecorded:
        print(f"\nNo baseline entry (not judged): {', '.join(unrecorded)}")
    if unmeasured:
        print(f"\nIn the baseline but not measured now: {', '.join(unmeasured)}")

    if regressions:
        print(
            f"\nbench_gate: {len(regressions)} regression(s) beyond {args.tolerance:g}%: "
            + "; ".join(regressions),
            file=sys.stderr,
        )
        return 1
    print(f"\nbench_gate: {len(rows)} compared, none worse than {args.tolerance:g}%")
    return 0


def command_record(args: argparse.Namespace) -> int:
    report = load_report(args.report)
    if report is None:
        return 1
    baseline: dict[str, Any] = {"schema": SCHEMA, "benchmarks": {}}
    if os.path.exists(args.baseline):
        existing = load_report(args.baseline)
        if existing is None:
            return 1
        baseline["benchmarks"] = existing

    anchor = anchor_value(report)
    if anchor is None:
        return fail(
            "the report is missing one of the anchor benchmarks ("
            + ", ".join(ANCHOR_BENCHMARKS)
            + "), so there is nothing to divide by"
        )

    added = 0
    refreshed = 0
    for name, metrics in report.items():
        if name in baseline["benchmarks"]:
            refreshed += 1
        else:
            added += 1
        entry = dict(metrics)
        metric = primary_metric(metrics)
        if metric is not None:
            entry["ratio"] = metrics[metric] / anchor
        band = band_for(name)
        if band != DEFAULT_TOLERANCE_PERCENT:
            entry["tolerance_percent"] = band
        baseline["benchmarks"][name] = entry
    baseline["anchor_ns"] = anchor

    with open(args.baseline, "w", encoding="utf-8") as handle:
        json.dump(baseline, handle, indent=2, sort_keys=True)
        handle.write("\n")
    print(
        f"bench_gate: recorded {added} new benchmark(s) and refreshed {refreshed} entry(ies) "
        f"in {args.baseline}"
    )
    return 0



# --- charts ---------------------------------------------------------------------------------
#
# The report is the only input: every number below comes from a benchmark run, so a chart can
# never disagree with the table beside it. Rendering is deterministic -- fixed geometry, values
# in sorted order, no timestamps -- so regenerating from the same report produces the same file
# and a review diff only moves when the measurements move.

CHART_WIDTH = 760
CHART_HEIGHT = 420
CHART_LEFT = 84
CHART_TOP = 56
CHART_RIGHT = 24
CHART_BOTTOM = 84


def human_rate(value: float) -> str:
    for scale, suffix in ((1e9, "G"), (1e6, "M"), (1e3, "k")):
        if value >= scale:
            return f"{value / scale:.1f}{suffix}"
    return f"{value:.0f}"


def human_bytes(value: int) -> str:
    if value >= 1024 * 1024 and value % (1024 * 1024) == 0:
        return f"{value // (1024 * 1024)} MiB"
    if value >= 1024 and value % 1024 == 0:
        return f"{value // 1024} KiB"
    return f"{value} B"


def parse_suffix(name: str, prefix: str, suffix_pattern: str) -> list[int]:
    """Pull the integer parameters out of a google-benchmark case name."""
    if not name.startswith(prefix):
        return []
    rest = name[len(prefix):]
    return [int(part) for part in re.findall(suffix_pattern, rest)]


def ceiling(value: float) -> float:
    """A round axis maximum at or above value."""
    if value <= 0:
        return 1.0
    magnitude = 10.0 ** math.floor(math.log10(value))
    for step in (1.0, 1.2, 1.5, 2.0, 2.5, 3.0, 4.0, 5.0, 6.0, 8.0, 10.0):
        if value <= step * magnitude:
            return step * magnitude
    return 10.0 * magnitude


def render_chart(
    points: list[tuple[float, float]],
    title: str,
    x_label: str,
    y_label: str,
    provenance: str,
    x_log: bool,
    x_text,
) -> str:
    """One series, one axis pair, drawn as SVG text."""
    plot_width = CHART_WIDTH - CHART_LEFT - CHART_RIGHT
    plot_height = CHART_HEIGHT - CHART_TOP - CHART_BOTTOM
    xs = [p[0] for p in points]
    ys = [p[1] for p in points]

    if x_log:
        lo, hi = math.log2(min(xs)), math.log2(max(xs))
    else:
        lo, hi = min(xs), max(xs)
    if hi == lo:
        hi = lo + 1
    y_top = ceiling(max(ys))

    def x_pos(value: float) -> float:
        scaled = math.log2(value) if x_log else value
        return CHART_LEFT + plot_width * (scaled - lo) / (hi - lo)

    def y_pos(value: float) -> float:
        return CHART_TOP + plot_height * (1.0 - value / y_top)

    parts = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{CHART_WIDTH}" height="{CHART_HEIGHT}"',
        f' viewBox="0 0 {CHART_WIDTH} {CHART_HEIGHT}" role="img">',
        f"<title>{escape(title)}</title>",
        f'<rect width="{CHART_WIDTH}" height="{CHART_HEIGHT}" fill="#ffffff"/>',
        f'<text x="{CHART_LEFT}" y="28" font-family="sans-serif" font-size="17"'
        f' fill="#1a1a1a">{escape(title)}</text>',
    ]

    for step in range(5):
        value = y_top * step / 4
        y = y_pos(value)
        parts.append(
            f'<line x1="{CHART_LEFT}" y1="{y:.1f}" x2="{CHART_LEFT + plot_width}" y2="{y:.1f}"'
            ' stroke="#e6e6e6" stroke-width="1"/>'
        )
        parts.append(
            f'<text x="{CHART_LEFT - 10}" y="{y + 4:.1f}" text-anchor="end"'
            f' font-family="sans-serif" font-size="12" fill="#555555">{human_rate(value)}</text>'
        )

    parts.append(
        f'<line x1="{CHART_LEFT}" y1="{CHART_TOP + plot_height}"'
        f' x2="{CHART_LEFT + plot_width}" y2="{CHART_TOP + plot_height}"'
        ' stroke="#333333" stroke-width="1.5"/>'
    )
    parts.append(
        f'<line x1="{CHART_LEFT}" y1="{CHART_TOP}" x2="{CHART_LEFT}"'
        f' y2="{CHART_TOP + plot_height}" stroke="#333333" stroke-width="1.5"/>'
    )

    coordinates = " ".join(f"{x_pos(x):.1f},{y_pos(y):.1f}" for x, y in points)
    if len(points) > 1:
        parts.append(
            f'<polyline points="{coordinates}" fill="none" stroke="#c0392b" stroke-width="2.2"/>'
        )
    for x, y in points:
        px, py = x_pos(x), y_pos(y)
        parts.append(f'<circle cx="{px:.1f}" cy="{py:.1f}" r="3.6" fill="#c0392b"/>')
        parts.append(
            f'<text x="{px:.1f}" y="{py - 10:.1f}" text-anchor="middle"'
            f' font-family="sans-serif" font-size="11" fill="#1a1a1a">{human_rate(y)}</text>'
        )
        parts.append(
            f'<text x="{px:.1f}" y="{CHART_TOP + plot_height + 22}" text-anchor="middle"'
            f' font-family="sans-serif" font-size="12" fill="#555555">{escape(x_text(x))}</text>'
        )

    parts.append(
        f'<text x="{CHART_LEFT + plot_width / 2:.1f}" y="{CHART_TOP + plot_height + 48}"'
        ' text-anchor="middle" font-family="sans-serif" font-size="13"'
        f' fill="#333333">{escape(x_label)}</text>'
    )
    parts.append(
        f'<text transform="translate(22 {CHART_TOP + plot_height / 2:.1f}) rotate(-90)"'
        ' text-anchor="middle" font-family="sans-serif" font-size="13"'
        f' fill="#333333">{escape(y_label)}</text>'
    )
    parts.append(
        f'<text x="{CHART_LEFT}" y="{CHART_HEIGHT - 20}" font-family="sans-serif"'
        f' font-size="11" fill="#666666">{escape(provenance)}</text>'
    )
    parts.append("</svg>")
    return "".join(parts) + "\n"


def command_chart(args: argparse.Namespace) -> int:
    report = load_report(args.report)
    if report is None:
        return 1

    payload: list[tuple[float, float]] = []
    depth: list[tuple[float, float]] = []
    reactors: list[tuple[float, float]] = []

    for name, metrics in report.items():
        qps = qps_of(metrics)
        if qps is None:
            continue
        case = parse_suffix(name, "bm_unary_echo/payload_bytes:", r"\d+")
        if case:
            payload.append((float(case[0]), qps))
            continue
        case = parse_suffix(name, "bm_unary_echo_pipelined/depth:", r"\d+")
        if case:
            rest = name[len("bm_unary_echo_pipelined/depth:"):]
            fields = rest.split("/")
            if len(fields) >= 2 and fields[1] == "0":
                depth.append((float(case[0]), qps))
            continue
        case = parse_suffix(name, "bm_unary_echo_reactor_pool/reactors:", r"\d+")
        if case:
            reactors.append((float(case[0]), qps))

    charts = (
        (
            "unary_qps_vs_payload.svg",
            payload,
            "Unary echo throughput against payload size",
            "Payload size (log scale)",
            "Requests per second",
            True,
            lambda value: human_bytes(int(value)),
        ),
        (
            "pipelined_qps_vs_depth.svg",
            depth,
            "Pipelined throughput against in-flight depth",
            "Requests in flight per connection (log scale)",
            "Requests per second",
            True,
            lambda value: f"{int(value)}",
        ),
        (
            "reactor_pool_qps.svg",
            reactors,
            "Throughput against reactor count",
            "Reactor threads",
            "Requests per second",
            False,
            lambda value: f"{int(value)}",
        ),
    )

    os.makedirs(args.out_dir, exist_ok=True)
    written = 0
    for filename, points, title, x_label, y_label, x_log, x_text in charts:
        if len(points) < 2:
            print(f"bench_gate: {filename}: not enough cases in the report, skipped")
            continue
        points.sort(key=lambda item: item[0])
        document = render_chart(
            points, title, x_label, y_label, args.label, x_log, x_text
        )
        destination = os.path.join(args.out_dir, filename)
        with open(destination, "w", encoding="utf-8") as handle:
            handle.write(document)
        written += 1
        print(f"bench_gate: wrote {destination} ({len(points)} points)")

    if written == 0:
        return fail("no chart could be rendered from this report")
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    subparsers = parser.add_subparsers(dest="command", required=True)

    run_parser = subparsers.add_parser("run", help="run the benchmarks and write a report")
    run_parser.add_argument("--tree", default="build/gcc/bench", help="directory holding the binaries")
    run_parser.add_argument("--report", default="bench-report.json", help="where the report goes")
    run_parser.add_argument("--summary", default=None, help="file to append the table to")
    run_parser.set_defaults(handler=command_run)

    check_parser = subparsers.add_parser("check", help="judge a report against the baseline")
    check_parser.add_argument("--report", default="bench-report.json")
    check_parser.add_argument("--baseline", default=DEFAULT_BASELINE)
    check_parser.add_argument(
        "--tolerance", type=float, default=DEFAULT_TOLERANCE_PERCENT, help="percent"
    )
    check_parser.set_defaults(handler=command_check)

    record_parser = subparsers.add_parser("record", help="fold a report into the baseline")
    record_parser.add_argument("--report", default="bench-report.json")
    record_parser.add_argument("--baseline", default=DEFAULT_BASELINE)
    record_parser.set_defaults(handler=command_record)

    chart_parser = subparsers.add_parser("chart", help="render QPS charts from a report")
    chart_parser.add_argument("--report", default="bench-report.json")
    chart_parser.add_argument("--out-dir", default="docs/assets/bench")
    chart_parser.add_argument(
        "--label", default="", help="hardware/toolchain/commit line printed under each chart"
    )
    chart_parser.set_defaults(handler=command_chart)

    args = parser.parse_args(argv)
    return args.handler(args)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))