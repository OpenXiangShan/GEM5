"""Compare checkpoint metrics from any gem5 performance profile."""

import json
import os
from http.client import HTTPException
from pathlib import Path

from repo_status import GitHub, deepseek, neutralize_mentions

from .perf_analysis import (
    WEIGHTED_METRICS,
    compare_summaries,
    read_legacy_scores,
    workload_ipc,
)


SUITES = {"overall_avg": "Overall", "int_avg": "Int", "fp_avg": "FP"}
PROMPT = """Review this gem5 performance comparison in English.
Write up to three short bullets covering overall change, gains and regressions.
Cite paired weighted counters by benchmark and value when available.
Score changes are relative percentages. Express differences between shares
in percentage points. Separate observations from hypotheses. One sampled run
cannot establish causality or significance. Do not invent missing evidence.
No links or mentions."""


def analyze(evidence, key):
    if not key:
        return "AI analysis unavailable (DEEPSEEK_API_KEY is not configured)."
    try:
        choice = deepseek(PROMPT, evidence, key, max_tokens=800)["choices"][0]
        content = choice["message"].get("content")
        if (
            choice.get("finish_reason") == "stop"
            and isinstance(content, str)
            and content.strip()
        ):
            return neutralize_mentions(content.strip())
        reason = choice.get("finish_reason")
        print(f"::warning::No usable AI analysis (finish_reason={reason})")
    except (HTTPException, OSError, RuntimeError, ValueError, LookupError, TypeError):
        print("::warning::Performance analysis failed")
    return "AI analysis unavailable. See the measured scores and counters."


def score_table(old, new, names):
    lines = ["| Score per GHz | Baseline | PR | Change |", "| --- | ---: | ---: | ---: |"]
    for name in names:
        change = new[name] / old[name] - 1
        lines.append(
            f"| {SUITES.get(name, name)} | {old[name]:.4f} "
            f"| {new[name]:.4f} | {change:+.3%} |"
        )
    return "\n".join(lines) if len(lines) > 2 else ""


def counter_table(base, candidate, names):
    lines = [
        "| Benchmark | Score Δ | " + " | ".join(WEIGHTED_METRICS.values()) + " |",
        "| --- |" + " ---: |" * (len(WEIGHTED_METRICS) + 1),
    ]
    paired = False
    for name in names:
        before = base.get("counters", {}).get(name, {})
        after = candidate.get("counters", {}).get(name, {})
        cells = []
        for metric in WEIGHTED_METRICS:
            if metric not in before or metric not in after:
                cells.append("—")
                continue
            paired = True
            fmt = ".2%" if metric.endswith("Bound") else ".4f"
            cells.append(f"{before[metric]:{fmt}} → {after[metric]:{fmt}}")
        change = candidate["scores"][name] / base["scores"][name] - 1
        lines.append(f"| {name} | {change:+.3%} | " + " | ".join(cells) + " |")
    if not paired:
        return ""
    return "Weighted counters (baseline → PR)\n\n" + "\n".join(lines)


def score_report(base, candidate, key=None):
    old, new = base["scores"], candidate["scores"]
    common = {name for name in old.keys() & new.keys() if old[name] > 0}

    def change(name):
        return new[name] / old[name] - 1

    suites = score_table(old, new, [name for name in SUITES if name in common])
    names = sorted(common - SUITES.keys(), key=lambda n: (change(n), n))
    breakdown = score_table(old, new, names)
    largest = sorted(names, key=lambda n: -abs(change(n)))[:6]
    counters = counter_table(base, candidate, largest)
    sections = [suites] if suites else []
    if counters:
        evidence = "\n\n".join([suites, breakdown, counters])
        sections.extend(["#### AI interpretation", analyze(evidence, key)])
    elif "workloads" in base:
        sections.append(
            "AI analysis skipped because paired weighted counters are unavailable."
        )
    if largest:
        sections.append("#### Largest score changes by magnitude")
        if counters:
            sections.extend([counters, "A dash marks missing or out-of-range data."])
        else:
            sections.append(score_table(old, new, largest))
        sections.append(
            "<details>\n<summary>All benchmark scores</summary>\n\n"
            f"{breakdown}\n\n</details>"
        )
    return "\n\n".join(sections)


def legacy_report(root):
    try:
        suite, old, old_avg = read_legacy_scores(root / "base/score.txt")
        other, new, new_avg = read_legacy_scores(root / "pr/score.txt")
    except (OSError, ValueError):
        return "No usable score.txt comparison available."

    if suite != other or old.keys().isdisjoint(new):
        return "No matching benchmarks in score.txt."
    # Averages across different sets of benchmarks are not comparable.
    if old.keys() == new.keys():
        old.update(old_avg)
        new.update(new_avg)
    return (
        "#### Scores from score.txt\n\n"
        "Checkpoint metrics unavailable. Only matching benchmarks are compared.\n\n"
        + score_report({"scores": old}, {"scores": new})
    )


def comparison(base, candidate, key):
    pairs = compare_summaries(base, candidate)
    old, new = base.get("scores", {}), candidate.get("scores", {})
    if (
        old
        and old.keys() == new.keys()
        and base.get("score_inputs") == candidate.get("score_inputs")
    ):
        return (
            f"Both runs passed all {len(pairs)} selected checkpoints.\n\n"
            + score_report(base, candidate, key)
        )

    # Profiles without comparable scores can still report paired IPC.
    rows = []
    for name, before, after in pairs:
        old_ipc = workload_ipc(before)
        new_ipc = workload_ipc(after)
        if old_ipc is not None and new_ipc is not None and old_ipc > 0:
            delta = new_ipc / old_ipc - 1
            rows.append((abs(delta), name, old_ipc, new_ipc, delta))
    header = f"Compared {len(pairs)} paired workloads. No comparable scores available."
    if not rows:
        return header
    table = [
        "| Workload | Baseline IPC | PR IPC | Change |",
        "| --- | ---: | ---: | ---: |",
    ]
    for _, name, old_ipc, new_ipc, delta in sorted(rows, reverse=True)[:6]:
        table.append(f"| {name} | {old_ipc:.6f} | {new_ipc:.6f} | {delta:+.2%} |")
    return header + "\n\n#### Largest IPC changes by magnitude\n\n" + "\n".join(table)


def report(pr, env):
    runs = f"{env['GITHUB_SERVER_URL']}/{env['GITHUB_REPOSITORY']}/actions/runs"
    head = pr["head"]["sha"]
    baseline = env.get("BASE_RUN_ID", "")
    header = (
        f"### {env['REPORT_TITLE']}\n\n"
        f"[PR head `{head[:12]}`]({runs}/{env['GITHUB_RUN_ID']})"
    )
    if env["PERF_RESULT"] != "success":
        return header + "\n\nPR performance run failed. See the linked Actions run."
    if env.get("METRICS_RESULT") == "failure":
        return header + "\n\nMetric retrieval failed. See the Actions logs."
    if not baseline:
        return header + "\n\nNo usable baseline was found. See the linked Actions run."
    base_sha = env["BASELINE_SHA"]
    header += f" · [Baseline `{base_sha[:12]}`]({runs}/{baseline})\n\n"
    merge_base = env["MERGE_BASE_SHA"]
    if base_sha != merge_base:
        header += f"> Using an earlier xs-dev baseline. No usable metrics for `{merge_base[:12]}`.\n\n"
    root = Path(env["RUNNER_TEMP"])
    base = root / "base/checkpoint_metrics.json"
    candidate = root / "pr/checkpoint_metrics.json"
    if not base.is_file() or not candidate.is_file():
        return header + legacy_report(root)
    try:
        before = json.loads(base.read_text())
        after = json.loads(candidate.read_text())
    except (OSError, ValueError):
        return header + "Checkpoint metric data is missing or invalid."
    if before.get("commit") != base_sha or after.get("commit") != head:
        return header + "Artifacts do not match the selected baseline and PR head."
    try:
        return header + comparison(before, after, env.get("DEEPSEEK_API_KEY"))
    except (KeyError, ValueError) as error:
        return header + f"Incompatible performance data. Comparison skipped ({error})."


if __name__ == "__main__":
    env = os.environ
    pr = json.loads(Path(env["GITHUB_EVENT_PATH"]).read_text())["pull_request"]
    body = report(pr, env)
    Path(env["GITHUB_STEP_SUMMARY"]).write_text(body)
    github = GitHub(env["GITHUB_REPOSITORY"], env["GH_TOKEN"])
    github.call(f"issues/{pr['number']}/comments", {"body": body}, "POST")
