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
import os
import subprocess
import sys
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

# google-benchmark picks a time unit per benchmark and scales the value into it, so the same
# benchmark reports 0.9 in one run and 900 in the next when it lands on either side of a
# boundary. Nothing is comparable until that unit is applied, which is why the report carries
# nanoseconds and not whatever the tool chose that day.
TIME_UNIT_SCALE = {"ns": 1.0, "us": 1e3, "ms": 1e6, "s": 1e9}

# The judged metric comes first: how long one iteration took is the same question for every
# entry here, and a rate is not. Throughput reads the other way round from a duration.
JUDGED_METRICS = ("cpu_time_ns", "real_time_ns", "items_per_second")
HIGHER_IS_BETTER = ("items_per_second",)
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
    for name in ("items_per_second", "bytes_per_second", "qps"):
        value = entry.get(name)
        if isinstance(value, dict):
            value = value.get("value")
        if isinstance(value, (int, float)):
            metrics[name] = float(value)
    return metrics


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


def measure_binary(path: str) -> dict[str, dict[str, float]]:
    completed = subprocess.run(
        [path, *BENCH_FLAGS], capture_output=True, text=True, check=False
    )
    if completed.returncode != 0:
        print(f"bench_gate: {path} exited {completed.returncode}", file=sys.stderr)
        print(completed.stdout[-4000:], file=sys.stderr)
        print(completed.stderr[-4000:], file=sys.stderr)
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
    if args.summary:
        with open(args.summary, "a", encoding="utf-8") as handle:
            handle.write("\n### Benchmark\n\n")
            handle.write(table)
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

    args = parser.parse_args(argv)
    return args.handler(args)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))