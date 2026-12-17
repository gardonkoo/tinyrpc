#!/usr/bin/env python3
"""Summarize GitHub Actions job timing for the current CI run.

Writes a Markdown table to the step summary (and optionally a JSON report
artifact) so CI cost and the critical path stay visible on every run.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import sys
import urllib.error
import urllib.request
from datetime import datetime, timezone
from pathlib import Path


def timestamp(value: str | None) -> datetime | None:
    if not value:
        return None
    return datetime.fromisoformat(value.replace("Z", "+00:00"))


def fetch_jobs(repo: str, run_id: str, token: str) -> list[dict]:
    jobs: list[dict] = []
    page = 1
    while page <= 20:
        url = (
            f"https://api.github.com/repos/{repo}/actions/runs/{run_id}/jobs"
            f"?per_page=100&page={page}&filter=all"
        )
        request = urllib.request.Request(
            url,
            headers={
                "Accept": "application/vnd.github+json",
                "Authorization": f"Bearer {token}",
                "User-Agent": "tinyrpc-ci-metrics",
                "X-GitHub-Api-Version": "2022-11-28",
            },
        )
        with urllib.request.urlopen(request, timeout=30) as response:
            payload = json.load(response)
        batch = payload.get("jobs", [])
        jobs.extend(batch)
        if len(batch) < 100:
            break
        page += 1
    return jobs


def summarize(jobs: list[dict]) -> dict:
    rows = []
    for job in jobs:
        started = timestamp(job.get("started_at"))
        completed = timestamp(job.get("completed_at"))
        wall = 0.0
        if started and completed:
            wall = max(0.0, (completed - started).total_seconds())
        rows.append(
            {
                "name": job.get("name", "?"),
                "status": job.get("status", ""),
                "conclusion": job.get("conclusion"),
                "started_at": job.get("started_at"),
                "completed_at": job.get("completed_at"),
                "wall_seconds": round(wall, 1),
                "billed_minutes": math.ceil(wall / 60.0) if wall > 0 else 0,
                "runner_name": job.get("runner_name"),
            }
        )
    total_wall = sum(row["wall_seconds"] for row in rows)
    billed = sum(row["billed_minutes"] for row in rows)
    return {
        "generated_at": datetime.now(timezone.utc).isoformat(),
        "job_count": len(rows),
        "total_wall_seconds": round(total_wall, 1),
        "total_job_minutes": round(total_wall / 60.0, 1),
        "billed_runner_minutes_estimate": billed,
        "jobs": sorted(rows, key=lambda row: row["wall_seconds"], reverse=True),
    }


def render_markdown(repo: str, run_id: str, report: dict, limit: int = 25) -> str:
    lines = [
        "## CI timing",
        "",
        f"- Repository: `{repo}`",
        f"- Run: `{run_id}`",
        f"- Jobs: {report['job_count']}",
        f"- Total job minutes (sum of wall time): **{report['total_job_minutes']}**",
        f"- Billed runner-minute estimate (ceil per job): **{report['billed_runner_minutes_estimate']}**",
        "",
        "| Job | Conclusion | Wall | Billed min |",
        "| --- | --- | ---: | ---: |",
    ]
    for row in report["jobs"][:limit]:
        minutes, seconds = divmod(int(row["wall_seconds"]), 60)
        lines.append(
            f"| {row['name']} | {row['conclusion'] or row['status']} | "
            f"{minutes}m{seconds:02d}s | {row['billed_minutes']} |"
        )
    if len(report["jobs"]) > limit:
        lines.append(f"| _… {len(report['jobs']) - limit} more jobs in artifact_ | | | |")
    lines.append("")
    return "\n".join(lines)


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", default=os.environ.get("GITHUB_REPOSITORY", ""))
    parser.add_argument("--run-id", default=os.environ.get("GITHUB_RUN_ID", ""))
    parser.add_argument("--summary", default=os.environ.get("GITHUB_STEP_SUMMARY", ""))
    parser.add_argument("--report", help="optional JSON report path")
    parser.add_argument("--token", default=os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN", ""))
    parser.add_argument("--limit", type=int, default=25)
    args = parser.parse_args(argv)

    if not args.repo or not args.run_id or not args.token:
        print("ci_metrics: missing repo, run id or token; skipping", file=sys.stderr)
        return 0
    try:
        jobs = fetch_jobs(args.repo, args.run_id, args.token)
        report = summarize(jobs)
        markdown = render_markdown(args.repo, args.run_id, report, args.limit)
        if args.report:
            Path(args.report).write_text(
                json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="utf-8"
            )
        if args.summary:
            with open(args.summary, "a", encoding="utf-8") as handle:
                handle.write(markdown + "\n")
        print(markdown)
        return 0
    except (urllib.error.URLError, TimeoutError, ValueError, OSError) as exc:
        print(f"::warning::ci_metrics could not read job timing: {exc}", file=sys.stderr)
        return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))