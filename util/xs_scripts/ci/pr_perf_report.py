"""Compare checkpoint metrics from any gem5 performance profile."""

import json
import os
from http.client import HTTPException
from pathlib import Path

from repo_status import GitHub, deepseek, neutralize_mentions

from .perf_analysis import (
    comparable_metrics,
    compare_summaries,
    metric_changes,
    read_legacy_scores,
    workload_ipc,
)


PROMPT = """Review this gem5 performance comparison in English.
Use the paired workload IPC and numeric counters to explain plausible
performance mechanisms. Cite exact workload names, metric names, and values.
Separate measured facts from hypotheses. One sampled run cannot establish
causality or significance. Do not invent missing evidence. Keep it concise.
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
    except (HTTPException, OSError, RuntimeError, ValueError, LookupError, TypeError):
        print("::warning::Performance analysis failed")
    return "AI analysis unavailable. See the measured workload metrics."


def score_table(old, new):
    lines = ["| Score | Baseline | Candidate | Change |", "| --- | ---: | ---: | ---: |"]
    for name in sorted(old.keys() & new.keys()):
        if old[name] <= 0:
            continue
        change = new[name] / old[name] - 1
        lines.append(f"| {name} | {old[name]:.4f} | {new[name]:.4f} | {change:+.2%} |")
    return "\n".join(lines) if len(lines) > 2 else ""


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
        + score_table(old, new)
    )


def render_changed_metrics(before, after):
    changes = metric_changes(comparable_metrics(before), comparable_metrics(after))
    rows = [
        (abs(delta), name, old, new, delta)
        for name, old, new, delta in changes
        if abs(delta) >= 0.01
    ]
    if not rows:
        return ""
    lines = ["| Metric | Baseline | PR | Change |", "| --- | ---: | ---: | ---: |"]
    for _, name, old, new, delta in sorted(rows, reverse=True)[:8]:
        lines.append(f"| `{name}` | {old:.6g} | {new:.6g} | {delta:+.2%} |")
    return "\n".join(lines)


def comparison(base, candidate, key):
    pairs = compare_summaries(base, candidate)
    old, new = base.get("scores", {}), candidate.get("scores", {})
    scores = ""
    if (
        old.keys() == new.keys()
        and base.get("score_inputs") == candidate.get("score_inputs")
    ):
        scores = score_table(old, new)
    rows = []
    evidence = []
    for name, before, after in pairs:
        old_ipc = workload_ipc(before)
        new_ipc = workload_ipc(after)
        if old_ipc is not None and new_ipc is not None and old_ipc > 0:
            delta = new_ipc / old_ipc - 1
            rows.append((abs(delta), name, old_ipc, new_ipc, delta))
    rows.sort(reverse=True)
    table = [
        "| Workload | Baseline IPC | Candidate IPC | Change |",
        "| --- | ---: | ---: | ---: |",
    ]
    for _, name, old_ipc, new_ipc, delta in rows:
        table.append(
            f"| {name} | {old_ipc:.6f} | {new_ipc:.6f} | {delta:+.2%} |"
        )
    for _, name, old_ipc, new_ipc, delta in rows[:6]:
        counters = render_changed_metrics(
            base["workloads"][name], candidate["workloads"][name]
        )
        if counters:
            evidence.append(
                f"{name}: IPC {old_ipc:.6f} -> {new_ipc:.6f} ({delta:+.2%})\n"
                + counters
            )
    counter_text = "\n\n".join(evidence) or "No paired counters changed by at least 1%."
    evidence = ["Workload IPC:", "\n".join(table), counter_text]
    if scores:
        evidence.extend(["Aggregate scores:", scores])
    interpretation = analyze("\n\n".join(evidence), key)
    score_section = f"#### Aggregate scores\n\n{scores}\n\n" if scores else ""
    return (
        f"Compared {len(pairs)} paired workloads.\n\n"
        "#### AI interpretation\n\n"
        f"{interpretation}\n\n"
        + score_section
        + "#### Workload IPC\n\n"
        + "\n".join(table)
        + "\n\n#### Largest counter changes\n\n"
        + counter_text
    )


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
