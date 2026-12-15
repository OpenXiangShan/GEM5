"""Report SPEC06 0.3c scores for a PR head and its xs-dev baseline."""

import json
import os
import re
from http.client import HTTPException
from pathlib import Path

from repo_status import GitHub, deepseek, neutralize_mentions

from .pr_03spec_metrics import METRICS, SUITES


PROMPT = """Review this gem5 SPEC06 0.3c performance comparison in English.
Write up to three short bullets covering overall change, gains and regressions.
Cite paired weighted counters by benchmark and value. Changes in percentages
are percentage points. Separate observations from hypotheses. One sampled run
cannot establish causality or significance. The head may include unrelated
differences. Do not invent missing values or code changes. No links or mentions."""


def analyze(evidence, key):
    if not key:
        return "AI analysis unavailable (DEEPSEEK_API_KEY is not configured)."
    try:
        choice = deepseek(PROMPT, evidence, key, max_tokens=600)["choices"][0]
        text = choice["message"]["content"]
        if (
            choice["finish_reason"] == "stop"
            and isinstance(text, str)
            and text.strip()
        ):
            return neutralize_mentions(text.strip())
    except (
        HTTPException,
        OSError,
        RuntimeError,
        ValueError,
        LookupError,
        TypeError,
    ):
        print("::warning::SPEC06 analysis failed")
    return "AI analysis unavailable. See the measured scores and counters."


def comparison(base, pr, key):
    old, new = base["scores"], pr["scores"]
    if (
        base["inputs"] != pr["inputs"]
        or base["slices"] != pr["slices"]
        or old.keys() != new.keys()
        or any(
            not re.fullmatch(r"[A-Za-z0-9_.-]+", name)
            or name in (".", "..")
            for name in old.keys() - SUITES.keys()
        )
    ):
        return "Incompatible SPEC06 inputs or coverage. Comparison skipped."

    def change(name):
        return new[name] / old[name] - 1

    def scores(names):
        lines = [
            "| Score per GHz | Baseline | PR | Change |",
            "| --- | ---: | ---: | ---: |",
        ]
        for name in names:
            lines.append(
                f"| {SUITES.get(name, name)} | {old[name]:.4f} "
                f"| {new[name]:.4f} | {change(name):+.3%} |"
            )
        return "\n".join(lines)

    names = [name for name in old if name not in SUITES]
    suites = scores(SUITES)
    breakdown = scores(sorted(names, key=change))
    lines = [
        "| Benchmark | Score Δ | " + " | ".join(METRICS.values()) + " |",
        "| --- |" + " ---: |" * (len(METRICS) + 1),
    ]
    has_evidence = False
    for name in sorted(names, key=lambda n: -abs(change(n)))[:6]:
        before, after = base["counters"][name], pr["counters"][name]
        cells = []
        for metric in METRICS:
            if metric not in before or metric not in after:
                cells.append("—")
                continue
            has_evidence = True
            fmt = ".2%" if metric.endswith("Bound") else ".4f"
            cells.append(f"{before[metric]:{fmt}} → {after[metric]:{fmt}}")
        lines.append(
            f"| {name} | {change(name):+.3%} | " + " | ".join(cells) + " |"
        )
    counters = "Weighted counters (baseline → PR)\n\n" + "\n".join(lines)
    analysis = "AI analysis skipped because paired diagnostic counters are unavailable."
    if has_evidence:
        analysis = analyze(f"{suites}\n\n{breakdown}\n\n{counters}", key)
    return (
        f"Both runs passed all {pr['slices']:d} selected checkpoints.\n\n{suites}\n\n"
        f"#### AI interpretation\n\n{analysis}\n\n"
        f"#### Largest score changes by magnitude\n\n{counters}\n\n"
        "A dash marks missing or out-of-range data.\n\n"
        "<details>\n<summary>All benchmark scores</summary>\n\n"
        f"{breakdown}\n\n</details>"
    )


def report(pr, env):
    runs = (
        f"{env['GITHUB_SERVER_URL']}/{env['GITHUB_REPOSITORY']}/actions/runs"
    )
    head = pr["head"]["sha"]
    baseline = env["BASE_RUN_ID"]
    title = f"### {env['REPORT_TITLE']}"
    tested = f"[PR head `{head[:12]}`]({runs}/{env['GITHUB_RUN_ID']})"
    header = f"{title}\n\n{tested}"
    if env["PERF_RESULT"] != "success":
        return header + "\n\nPR test failed. See the linked run."
    if env.get("SCORES_RESULT") == "failure":
        return header + "\n\nScore retrieval failed. See the linked run."
    if not baseline:
        return header + "\n\nNo usable baseline found. See the linked run."

    merge_base = env["MERGE_BASE_SHA"]
    base = env["BASELINE_SHA"]
    header += f" · [Baseline `{base[:12]}`]({runs}/{baseline})\n\n"
    if base != merge_base:
        header += (
            f"> Warning: No usable scores for merge base `{merge_base[:12]}`. "
            f"Using earlier xs-dev baseline `{base[:12]}`.\n\n"
        )
    root = Path(env["RUNNER_TEMP"])
    try:
        before = json.loads((root / "base/metrics_summary.json").read_text())
        after = json.loads((root / "pr/metrics_summary.json").read_text())
    except FileNotFoundError:
        return header + (
            "Performance comparison unavailable. "
            "One or both runs lack a validated metrics summary. "
            "See the linked Actions logs for details."
        )
    if before["commit"] != base or after["commit"] != head:
        return header + "Artifacts do not match the selected baseline and PR head."
    return header + comparison(before, after, env.get("DEEPSEEK_API_KEY"))


if __name__ == "__main__":
    env = os.environ
    pr = json.loads(Path(env["GITHUB_EVENT_PATH"]).read_text())["pull_request"]
    body = report(pr, env)
    Path(env["GITHUB_STEP_SUMMARY"]).write_text(body)
    github = GitHub(env["GITHUB_REPOSITORY"], env["GH_TOKEN"])
    github.call(f"issues/{pr['number']}/comments", {"body": body}, "POST")
