"""Build an offline dashboard from archived XS-GEM5 trace results."""

import argparse
import base64
import csv
import io
import json
import math
import os
from pathlib import Path
import re
import shlex
import statistics
import subprocess
import sys
from tempfile import TemporaryDirectory
from textwrap import wrap

from .benchmarks import resolve_benchmark
from .perf_archive import ARCHIVES
from .trace_metrics import (
    filter_summary,
    METRIC_SPECS,
    load_or_parse_archive,
    parse_metadata,
    write_bytes_atomic,
    write_json_atomic,
    write_text_atomic,
)

MATRIX_METRICS = (
    "ipc", "branch_mpki", "mbtb_taken_miss_mpki", "l1i_mpki", "l1d_mpki",
    "l2_inst_mpki", "td_frontend", "td_bad_spec", "td_backend", "host_kips",
)
STEP_IPC = "step_delta_ipc_pct"
HTML_METRICS = (
    "ipc", STEP_IPC, *MATRIX_METRICS[1:], "non_ctrl_squash_mpki",
)
IMPACT_METRICS = ("branch_mpki", "mbtb_taken_miss_mpki", "l1i_mpki")
PAIR_METRICS = (*IMPACT_METRICS, "l2_inst_mpki")
OVERALL_GEO = "Overall (GeoMean)"
OVERALL_ARITH = "Overall (ArithMean)"
CHART_TITLES = {
    "01_multi_metric_timeline": "Multi-metric timeline",
    "02a_step_delta_heatmap": "IPC change vs previous commit",
    "02b_cum_delta_heatmap": "IPC change vs first commit",
    "03_topdown_evolution": "Topdown evolution",
    "04_ab_commit_diff": "Commit pair comparison",
    "05_category_small_multiples": "Workload or category IPC",
}


def git(repo, *args, stderr=None):
    cmd = ["git", "-C", str(repo), *args]
    with subprocess.Popen(
        cmd, stdout=subprocess.PIPE, stderr=stderr, text=True
    ) as proc:
        out, _ = proc.communicate()
        if proc.returncode:
            raise subprocess.CalledProcessError(proc.returncode, cmd, out)
    return out.strip()


def commit_details(repo, sha, on_branch=False, quiet=False):
    sha, short, date, subject = git(
        repo, "show", "-s", "--format=%H%x00%h%x00%cs%x00%s", sha, "--",
        stderr=subprocess.DEVNULL if quiet else None,
    ).split("\0", 3)
    pr = re.search(
        r"\(#(\d+)\)|\b(?:Merge pull request\s+|PR\s*)#(\d+)\b",
        subject, re.IGNORECASE,
    )
    return {
        "sha": sha,
        "short": short,
        "date": date,
        "subject": subject,
        "pr_number": int(pr[1] or pr[2]) if pr else None,
        "on_branch": on_branch,
        "tag": f"{date.replace('-', '')}_{short}",
        "extra_run": False,
    }


def commit_sha(repo, ref):
    return git(
        repo, "rev-parse", "--verify", "--end-of-options", ref + "^{commit}"
    )


def ensure_not_shallow(repo):
    if git(repo, "rev-parse", "--is-shallow-repository") == "true":
        raise ValueError(
            "shallow git repository detected; fetch full history "
            "(e.g. git fetch --unshallow) before running trace_dashboard"
        )


def resolve_lineage(repo, ref, base_branch, max_commits=50, since=None):
    """Return oldest-first first-parent history and flag feature commits."""
    ensure_not_shallow(repo)
    target = commit_sha(repo, ref)
    base = commit_sha(repo, base_branch)
    base_fp = set(git(repo, "rev-list", "--first-parent", base).splitlines())
    target_fp = git(repo, "rev-list", "--first-parent", target).splitlines()
    fp_base = next((sha for sha in target_fp if sha in base_fp), None)
    options = ["rev-list", "--first-parent", "--reverse"]
    if since:
        options.append(f"--since={since}")
    if fp_base is None:
        branch = git(
            repo, *options, "-n", str(max_commits), target
        ).splitlines()
        return [commit_details(repo, sha, on_branch=True) for sha in branch]
    mainline = git(
        repo, *options, "-n", str(max_commits), fp_base
    ).splitlines()
    branch = (
        git(repo, *options, f"{fp_base}..{target}").splitlines()
        if fp_base != target else []
    )
    return [
        *[commit_details(repo, sha) for sha in mainline],
        *[commit_details(repo, sha, on_branch=True) for sha in branch],
    ]


def normalize_extra_args(raw, repo=None):
    try:
        tokens = shlex.split(raw or "")
    except ValueError:
        return None
    if repo is not None:
        repo_str = str(repo)
        tokens = [
            tok.replace("${GEM5_HOME}", repo_str).replace(
                "$GEM5_HOME", repo_str
            )
            for tok in tokens
        ]
    return tuple(tokens)


def match_archives(
    suite_dir, lineage, load, first_parents, base_branch, config="kmhv3",
    extra_args="", ignore_extra_args=False, repo=None,
):
    """Join archives by full commit SHA and prefer complete, newer runs."""
    eligible = {commit["sha"] for commit in lineage}
    selected = {}
    skipped = dict(
        skipped_side_branch=0, skipped_unmatched=0, skipped_filtered=0
    )
    mainline_name = base_branch.removeprefix("refs/heads/").removeprefix(
        "refs/remotes/"
    )
    mainline_names = {mainline_name, mainline_name.partition("/")[2]}
    want_flags = normalize_extra_args(extra_args, repo)
    for path in sorted(suite_dir.iterdir()) if suite_dir.is_dir() else ():
        if not path.is_dir() or path.is_symlink():
            continue
        metadata = parse_metadata(path)
        sha = metadata.get("commit", "").lower()
        if not re.fullmatch(r"[0-9a-f]{40}", sha):
            skipped["skipped_unmatched"] += 1
            continue
        if config and metadata.get("config_name") != config:
            skipped["skipped_filtered"] += 1
            continue
        flags = metadata.get("extra_args", "")
        if not ignore_extra_args and (
            want_flags is None
            or normalize_extra_args(flags, repo) != want_flags
        ):
            skipped["skipped_filtered"] += 1
            continue
        if sha not in eligible:
            branch = metadata.get("branch", "").removeprefix("refs/heads/")
            side = sha not in first_parents and branch not in mainline_names
            key = "skipped_side_branch" if side else "skipped_unmatched"
            skipped[key] += 1
            continue
        summary = load(path)
        if (
            summary.get("passed_mtime_ns") is None
            and not summary.get("verified_source", False)
        ):
            skipped["skipped_filtered"] += 1
            continue
        rank = (
            summary["complete"],
            bool(summary.get("verified_source", False)),
            summary["expected_count"],
            summary["scorable_count"],
            metadata.get("timestamp", ""),
            path.name,
        )
        if sha not in selected or rank > selected[sha][0]:
            selected[sha] = rank, summary
    timeline = [
        commit | {"summary": selected[commit["sha"]][1]}
        for commit in lineage if commit["sha"] in selected
    ]
    return timeline, skipped


def extra_commit(repo, label, summary):
    metadata = summary["metadata"]
    sha = metadata.get("commit", "").lower()
    if re.fullmatch(r"[0-9a-f]{40}", sha):
        try:
            details = commit_details(repo, sha, on_branch=True, quiet=True)
        except subprocess.CalledProcessError:
            details = None
    else:
        sha, details = "", None
    if details is None:
        timestamp = metadata.get("timestamp", "")
        date = re.match(r"(\d{4})(\d{2})(\d{2})", timestamp)
        details = {
            "sha": sha,
            "short": sha[:10],
            "date": "-".join(date.groups()) if date else "",
            "subject": label,
            "pr_number": None,
            "on_branch": True,
        }
    return details | {"tag": label, "extra_run": True, "summary": summary}


def mark_manifest_changes(timeline):
    for index, entry in enumerate(timeline):
        entry["manifest_changed"] = bool(index) and (
            entry["summary"]["manifest_sha256"]
            != timeline[index - 1]["summary"]["manifest_sha256"]
        )


def difference(base, target, percent=False):
    if base is None or target is None or (percent and base == 0):
        return None
    delta = (target / base - 1) * 100 if percent else target - base
    return delta if math.isfinite(delta) else None


def row_deltas(base, target, metrics=IMPACT_METRICS):
    return {
        "ipc_pct": difference(base.get("ipc"), target.get("ipc"), True),
        **{
            key + "_diff": difference(base.get(key), target.get(key))
            for key in metrics
        },
    }


def _trace_window(summary, name):
    row = summary.get("traces", {}).get(name, {})
    return row.get("expected_warmup_insts"), row.get("expected_sample_insts")


def comparable_workload_names(base, target):
    """Return workloads whose measured traces, windows, and weights match."""
    bsum, tsum = base["summary"], target["summary"]
    before, after = bsum["workloads"], tsum["workloads"]
    common = before.keys() & after.keys()
    bmode = bsum.get("aggregation_mode", "unweighted")
    tmode = tsum.get("aggregation_mode", "unweighted")
    if bmode != tmode:
        return set()
    if bmode == "unweighted":
        comparable = set()
        for name in common:
            bw, tw = _trace_window(bsum, name), _trace_window(tsum, name)
            if (
                bw[0] is not None and tw[0] is not None and bw[0] != tw[0]
            ) or (
                bw[1] is not None and tw[1] is not None and bw[1] != tw[1]
            ):
                continue
            comparable.add(name)
        return comparable
    bweights = bsum.get("weights") or {}
    tweights = tsum.get("weights") or {}
    btraces, ttraces = bsum.get("traces", {}), tsum.get("traces", {})
    comparable = set()
    for name in common:
        bw = bweights.get(name, {})
        tw = tweights.get(name, {})
        bp = {n: w for n, w in bw.items() if n in btraces}
        tp = {n: w for n, w in tw.items() if n in ttraces}
        if not bp or bp != tp:
            continue
        if all(
            _trace_window(bsum, n) == _trace_window(tsum, n)
            or None in (*_trace_window(bsum, n), *_trace_window(tsum, n))
            for n in bp
        ):
            comparable.add(name)
    return comparable


def assess_comparability(base, target):
    """Check whether overall summary metrics compare like-for-like runs."""
    bsum, tsum = base["summary"], target["summary"]
    notes = []
    if not (bsum.get("complete") and tsum.get("complete")):
        notes.append("incomplete archive coverage")
    if set(bsum.get("traces", {})) != set(tsum.get("traces", {})):
        notes.append("different scorable trace sets")
    elif comparable_workload_names(base, target) != (
        bsum["workloads"].keys() | tsum["workloads"].keys()
    ):
        notes.append("window or weight mismatch")
    bcfg = bsum.get("metadata", {}).get("config_name", "")
    tcfg = tsum.get("metadata", {}).get("config_name", "")
    if bcfg and tcfg and bcfg != tcfg:
        notes.append(f"different configs ({bcfg} vs {tcfg})")
    bargs = normalize_extra_args(bsum.get("metadata", {}).get("extra_args", ""))
    targs = normalize_extra_args(tsum.get("metadata", {}).get("extra_args", ""))
    if bargs != targs:
        notes.append("different extra_args")
    return not notes, notes


def workload_deltas(
    base, target, metrics=IMPACT_METRICS, comparable_only=False
):
    before = base["summary"]["workloads"]
    after = target["summary"]["workloads"]
    names = (
        comparable_workload_names(base, target)
        if comparable_only else (before.keys() & after.keys())
    )
    return [
        {"workload": name} | row_deltas(before[name], after[name], metrics)
        for name in sorted(names)
    ]


def detect_changepoints(
    timeline, ipc_threshold=0.2, workload_ipc_threshold=1.0,
    mpki_threshold=0.05, l1i_threshold=0.15, lineage=None,
):
    """Test adjacent runs and describe their first-parent span when known."""
    positions = {
        entry["sha"]: index for index, entry in enumerate(lineage or ())
        if entry.get("sha")
    }
    changes = []
    for index, (base, target) in enumerate(zip(timeline, timeline[1:]), 1):
        overall_comparable, comparability_notes = assess_comparability(
            base, target
        )
        overall = row_deltas(
            base["summary"]["overall"], target["summary"]["overall"]
        )
        overall["overall_ipc_pct"] = overall.pop("ipc_pct")
        impacts = [
            row for row in workload_deltas(
                base, target, comparable_only=True
            )
            if row["ipc_pct"] is not None
        ]
        impacts.sort(key=lambda row: -abs(row["ipc_pct"]))
        maximum = abs(impacts[0]["ipc_pct"]) if impacts else None
        overall["max_abs_workload_ipc_pct"] = maximum
        thresholds = {
            "overall_ipc_pct": ipc_threshold,
            "max_abs_workload_ipc_pct": workload_ipc_threshold,
            "branch_mpki_diff": mpki_threshold,
            "mbtb_taken_miss_mpki_diff": mpki_threshold,
            "l1i_mpki_diff": l1i_threshold,
        }
        reasons = []
        for key, minimum in thresholds.items():
            if not overall_comparable and key != "max_abs_workload_ipc_pct":
                continue
            if overall[key] is not None:
                magnitude = abs(overall[key])
                if magnitude >= minimum or math.isclose(magnitude, minimum):
                    reasons.append(key)
        if reasons:
            same_sha = bool(
                base.get("sha") and target.get("sha")
                and base["sha"] == target["sha"]
            )
            start = positions.get(base.get("sha"))
            stop = positions.get(target.get("sha"))
            span = (
                lineage[start + 1:stop + 1]
                if start is not None and stop is not None and start <= stop
                else None
            )
            if same_sha:
                attribution_kind = "same_commit"
                intervening_commits = 0
                intervening_prs = []
                pr_number = None
            elif span is not None:
                intervening_commits = len(span)
                attribution_kind = (
                    "single_commit"
                    if intervening_commits == 1 else "multi_commit"
                )
                intervening_prs = list(dict.fromkeys(
                    entry["pr_number"] for entry in span
                    if entry.get("pr_number") is not None
                ))
                pr_number = target["pr_number"]
            else:
                intervening_commits = None
                intervening_prs = []
                attribution_kind = (
                    "cross_branch" if lineage is not None else "unknown_span"
                )
                pr_number = (
                    None if lineage is not None else target["pr_number"]
                )
            changes.append({
                "index": index,
                "base": base["tag"],
                "target": target["tag"],
                "commit": target["sha"],
                "short_sha": target["short"],
                "pr_number": pr_number,
                "subject": target["subject"],
                "attribution_kind": attribution_kind,
                "intervening_commits": intervening_commits,
                "intervening_prs": intervening_prs,
                "overall_comparable": overall_comparable,
                "comparability_notes": comparability_notes,
                "reasons": reasons,
                "overall_deltas": overall,
                "top_workloads": impacts[:5],
            })
    return changes


def resolve_pair(repo, timeline, requested, changes):
    if requested:
        pair = []
        for selector in requested:
            exact = [item for item in timeline if item["tag"] == selector]
            if exact:
                pair.append(exact[0])
                continue
            matches = [
                item for item in timeline
                if item["sha"].startswith(selector.lower())
            ] if re.fullmatch(r"[0-9a-fA-F]{1,40}", selector) else []
            if not matches:
                try:
                    sha = commit_sha(repo, selector)
                except subprocess.CalledProcessError:
                    return None
                matches = [item for item in timeline if item["sha"] == sha]
            distinct_shas = {
                item["sha"] for item in matches if item.get("sha")
            }
            if len(distinct_shas) > 1:
                return None
            historical = [item for item in matches if not item["extra_run"]]
            chosen = historical or matches
            if len(chosen) != 1:
                return None
            pair.append(chosen[0])
        return tuple(pair)
    if len(timeline) < 2:
        return None
    if changes:
        index = changes[-1]["index"]
        return timeline[index - 1], timeline[index]
    return timeline[0], timeline[-1]


def metric_value(entry, kind, name, metric):
    summary = entry["summary"]
    if kind == "overall":
        return summary["overall"].get(name or metric)
    return summary[kind].get(name, {}).get(metric)


def matrix_rows(timeline, metric):
    """Return labeled workload, category and overall rows in display order."""
    rows = []
    for kind in ("workloads", "categories"):
        names = sorted({
            name for entry in timeline for name in entry["summary"][kind]
        })
        rows.extend(
            (
                f"Category: {name}" if kind == "categories" else name,
                [
                    metric_value(entry, kind, name, metric)
                    for entry in timeline
                ],
            )
            for name in names
        )
    rows.append((
        OVERALL_GEO if metric == "ipc" else "Overall",
        [metric_value(entry, "overall", "", metric) for entry in timeline],
    ))
    if metric == "ipc":
        rows.append((
            OVERALL_ARITH,
            [metric_value(entry, "overall", "ipc_arith", metric)
             for entry in timeline],
        ))
    return rows


def step_values(values):
    return [None] * bool(values) + [
        difference(base, target, True)
        for base, target in zip(values, values[1:])
    ]


def display(value, fmt=".6f"):
    return "—" if value is None else format(value, fmt)


def md_text(value):
    text = str(value)
    for src, dst in (
        ("\r", " "),
        ("\n", " "),
        ("|", r"\|"),
        ("<", "&lt;"),
        (">", "&gt;"),
        ("[", r"\["),
        ("]", r"\]"),
        ("`", r"\`"),
    ):
        text = text.replace(src, dst)
    return text


def md_table(headers, rows):
    def row(fields):
        return "| " + " | ".join(map(md_text, fields)) + " |"
    return "\n".join(
        [row(headers), row(["---"] * len(headers)), *map(row, rows)]
    )


def window_policy(timeline, suite_notes):
    summary = timeline[-1]["summary"] if timeline else {}
    stats = summary.get("window_stats")

    def bounds(key):
        low, high = (stats[f"{bound}_{key}"] for bound in ("min", "max"))
        unit = "M" if high >= 1_000_000 else ""
        if unit:
            return f"{low / 1e6:.1f}M–{high / 1e6:.1f}M"
        return f"{low:,}–{high:,}"

    return {
        "window_stats": stats,
        "window_summary": (
            f"Window: warmup {bounds('warmup')}, sample {bounds('sample')} "
            f"(total {bounds('total')})" if stats else ""
        ),
        "window_notes": [*summary.get("manifest_notes", []), *suite_notes],
    }


def write_tables(
    directory, suite, timeline, changes, skipped, policy, pair_error=None
):
    directory.mkdir(parents=True, exist_ok=True)
    tags = [entry["tag"] for entry in timeline]
    for key in MATRIX_METRICS:
        buf = io.StringIO(newline="")
        writer = csv.writer(buf)
        writer.writerow(["Workload", *tags])
        for name, values in matrix_rows(timeline, key):
            writer.writerow([name, *values])
        write_bytes_atomic(
            directory / f"{key}_matrix.csv", buf.getvalue().encode("utf-8")
        )
    buf = io.StringIO(newline="")
    writer = csv.writer(buf)
    writer.writerow([
        "suite", "run_tag", "commit", "short_sha", "date", "pr", "workload",
        "metric", "value",
    ])
    for entry in timeline:
        prefix = [
            suite, entry["tag"], entry["sha"], entry["short"],
            entry["date"], entry["pr_number"],
        ]
        summary = entry["summary"]
        rows = list(summary["workloads"].items())
        rows.extend(
            (f"Category: {name}", row)
            for name, row in summary["categories"].items()
        )
        rows.append(("Overall", summary["overall"]))
        for name, row in rows:
            for metric, value in row.items():
                if metric in METRIC_SPECS or metric == "ipc_arith":
                    writer.writerow([*prefix, name, metric, value])
    write_bytes_atomic(
        directory / "metrics_long.csv", buf.getvalue().encode("utf-8")
    )
    write_summary_table(
        directory, suite, timeline, tags, skipped, policy, pair_error=pair_error
    )
    write_json_atomic(directory / "changepoints.json", changes)
    write_changepoints(directory, changes)


def write_summary_table(
    directory, suite, timeline, tags, skipped, policy, pair_error=None
):
    window = [policy["window_summary"], *policy["window_notes"]]
    window = [line for line in window if line]
    if not window:
        window = ["No window policy recorded."]
    unverified = [
        entry["tag"] for entry in timeline
        if not entry["summary"].get("verified_source", True)
    ]
    lines = [
        f"# {suite}", "",
        "## Window policy", "", *(f"- {md_text(line)}" for line in window), "",
        f"Matched commits: {sum(not e['extra_run'] for e in timeline)}",
        f"Extra runs: {sum(e['extra_run'] for e in timeline)}",
        f"Skipped side-branch runs: {skipped['skipped_side_branch']}",
        f"Skipped unmatched runs: {skipped['skipped_unmatched']}",
        f"Skipped filtered runs: {skipped['skipped_filtered']}",
    ]
    if unverified:
        lines.append(
            "Unverified ad-hoc runs: " + ", ".join(map(md_text, unverified))
        )
    if pair_error:
        lines.append(f"Pair comparison warning: {md_text(pair_error)}")
    lines.extend([
        "",
        "## Timeline", "",
        md_table(
            ("Commit", "Date", "PR", "Subject", "Scorable", "Manifest change"),
            (
                (
                    entry["tag"], entry["date"],
                    entry["pr_number"] or "—", entry["subject"],
                    f"{entry['summary']['scorable_count']}/"
                    f"{entry['summary']['expected_count']}",
                    "Yes" if entry["manifest_changed"] else "—",
                )
                for entry in timeline
            ),
        ),
    ])
    if timeline:
        base = timeline[0]
        if timeline[-1]["on_branch"]:
            base = next(
                (
                    entry for entry in reversed(timeline)
                    if not entry["on_branch"]
                ),
                base,
            )
        first = base["summary"]["overall"]
        latest = timeline[-1]["summary"]["overall"]
        lines.extend([
            "", f"## {tags[-1]} vs {base['tag']}", "",
            md_table(
                ("Metric", "First", "Latest", "Change"),
                (
                    (
                        METRIC_SPECS[key].label,
                        display(first[key], METRIC_SPECS[key].fmt),
                        display(latest[key], METRIC_SPECS[key].fmt),
                        display(
                            difference(first[key], latest[key], key == "ipc"),
                            "+.2f" if key == "ipc" else "+.6f",
                        ) + (" %" if key == "ipc" else ""),
                    )
                    for key in MATRIX_METRICS
                ),
            ),
        ])
    rows = [
        (name, *(display(value) for value in values))
        for name, values in matrix_rows(timeline, "ipc")
    ]
    for key in MATRIX_METRICS[1:]:
        spec = METRIC_SPECS[key]
        rows.append((
            spec.label, *(display(e["summary"]["overall"][key], spec.fmt)
                          for e in timeline),
        ))
    lines.extend([
        "", "## IPC and overall metrics", "",
        md_table(["Workload or metric", *tags], rows),
    ])
    write_text_atomic(
        directory / "summary_table.md", "\n".join(lines) + "\n"
    )


def write_changepoints(directory, changes):
    lines = ["# Changepoints", ""]
    if not changes:
        lines.append("No changepoints detected.")
    for change in changes:
        kind = change.get("attribution_kind")
        count = change["intervening_commits"]
        if kind == "same_commit":
            attribution = [
                "**Same-commit run comparison** (0 intervening commits)", "",
                f"`{change['commit']}` {md_text(change['subject'])}",
            ]
        elif kind == "cross_branch":
            ref = change["commit"] or change["target"]
            attribution = [
                "**Cross-branch / unlinked run comparison**", "",
                f"`{ref}` {md_text(change['subject'])}",
            ]
        elif count and count > 1:
            prs = ", ".join(f"#{pr}" for pr in change["intervening_prs"])
            attribution = [
                f"**Span: {count} commits" + (f" (PRs {prs})" if prs else "")
                + "**", "",
                f"Target commit `{change['commit']}` "
                f"{md_text(change['subject'])}",
            ]
        else:
            attribution = [
                f"`{change['commit']}` {md_text(change['subject'])}",
                f"PR: {change['pr_number'] or '—'}",
            ]
        if not change.get("overall_comparable", True):
            notes = "; ".join(change.get("comparability_notes") or [])
            attribution.append(
                f"Comparability: partial/non-comparable ({md_text(notes)})"
            )
        lines.extend([
            f"## {md_text(change['base'])} → {md_text(change['target'])}", "",
            *attribution, "",
            "Triggers: " + ", ".join(change["reasons"]), "",
            md_table(
                ("Overall IPC %", "Max workload IPC %", "Branch MPKI Δ",
                 "mBTB MPKI Δ", "L1I MPKI Δ"),
                [[display(value, "+.4f") for value in (
                    change["overall_deltas"][key] for key in (
                        "overall_ipc_pct", "max_abs_workload_ipc_pct",
                        *(metric + "_diff" for metric in IMPACT_METRICS),
                    )
                )]],
            ), "",
            md_table(
                ("Workload", "IPC %", "Branch MPKI Δ", "mBTB MPKI Δ",
                 "L1I MPKI Δ"),
                (
                    (row["workload"], display(row["ipc_pct"], "+.4f"),
                     *(display(row[key + "_diff"], "+.4f")
                       for key in IMPACT_METRICS))
                    for row in change["top_workloads"]
                ),
            ), "",
        ])
    write_text_atomic(
        directory / "changepoints.md", "\n".join(lines) + "\n"
    )


def plot_values(values):
    return [float("nan") if value is None else value for value in values]


def overall_series(timeline, key):
    return [entry["summary"]["overall"].get(key) for entry in timeline]


NAVY = "#1d4ed8"
TEAL = "#0f766e"
AMBER = "#d97706"
CORAL = "#dc2626"
SLATE = "#64748b"
VIOLET = "#7c3aed"
INK = "#0f172a"
GUIDE = "#94a3b8"
MARKER = {
    "marker": "o", "markersize": 4, "markeredgecolor": "white",
    "markeredgewidth": 0.6,
}
LEGEND_ABOVE = {
    "bbox_to_anchor": (0, 1.02, 1, 0.12), "loc": "lower left",
    "frameon": False, "borderaxespad": 0,
}


def timeline_ticks(axis, timeline):
    last = len(timeline) - 1
    intervals = min(last, 13)
    ticks = [round(i * last / intervals)
             for i in range(intervals + 1)] if intervals else [0]
    labels = []
    for i in ticks:
        entry = timeline[i]
        label = entry["tag"]
        if not entry["extra_run"]:
            label = f"{entry['date'][5:]} · {entry['short']}"
        labels.append(label)
    axis.set_xticks(ticks, labels, rotation=35, ha="right")


def chart_title(figure, title, *subtitles):
    lines = [title]
    for subtitle in subtitles:
        if subtitle:
            lines.extend(wrap(subtitle, width=110))
    figure.suptitle("\n".join(lines), linespacing=1.4)


def timeline_badges(figure, axis, changes, count):
    if not changes:
        return
    figure.canvas.draw()
    renderer = figure.canvas.get_renderer()
    tiers = (0.97, 0.88, 0.79)
    occupied = [[] for _ in tiers]
    next_tier = 0
    for change in changes:
        kind = change.get("attribution_kind")
        span = change["intervening_commits"]
        if kind in ("same_commit", "cross_branch"):
            label = change["target"]
        elif span and span > 1:
            label = f"{span} commits"
        elif change["pr_number"]:
            label = f"#{change['pr_number']}"
        else:
            label = change["short_sha"] or change["target"]
        index = change["index"]
        badge = axis.annotate(
            label, (index, tiers[0]), xycoords=axis.get_xaxis_transform(),
            xytext=(-3 if index >= count / 2 else 3, 0),
            textcoords="offset points", va="top",
            ha="right" if index >= count / 2 else "left",
            fontsize=7.5, zorder=6,
            bbox={"boxstyle": "round,pad=0.2", "facecolor": "#ffffffe6",
                  "edgecolor": GUIDE, "linewidth": 0.6},
        )
        badge.set_in_layout(False)
        for offset in range(len(tiers)):
            tier = (next_tier + offset) % len(tiers)
            badge.xy = (index, tiers[tier])
            extent = badge.get_window_extent(renderer)
            if all(
                extent.x1 + 6 < ox0 or extent.x0 > ox1 + 6
                for ox0, ox1 in occupied[tier]
            ):
                occupied[tier].append((extent.x0, extent.x1))
                next_tier = (tier + 1) % len(tiers)
                break
        else:
            badge.remove()


def plot_timeline(plt, timeline, changes, policy):
    figure, axes = plt.subplots(
        4, 1, sharex=True, figsize=(14, 11.5), layout="constrained"
    )
    panels = (
        ("Overall IPC (GeoMean)", ("ipc",), (NAVY,)),
        ("Branch & mBTB MPKI", ("branch_mpki", "mbtb_taken_miss_mpki"),
         (TEAL, AMBER)),
        ("Cache MPKI", ("l1i_mpki", "l1d_mpki", "l2_inst_mpki"),
         (NAVY, CORAL, VIOLET)),
        ("Simulation Speed\n(Host KIPS)", ("host_kips",), (SLATE,)),
    )
    for axis, (title, keys, colors) in zip(axes, panels):
        axis.set_ylabel(title)
        for key, color in zip(keys, colors):
            axis.plot(
                plot_values(overall_series(timeline, key)), color=color,
                label=METRIC_SPECS[key].label, **MARKER,
            )
        axis.legend(ncol=3, **LEGEND_ABOVE)
        for change in changes:
            axis.axvline(
                change["index"], ls="--", color=GUIDE, lw=0.8, zorder=1
            )
        for index, entry in enumerate(timeline):
            if entry["manifest_changed"]:
                axis.axvline(index, ls=":", color=VIOLET, lw=1.3, zorder=2)
    ipc = overall_series(timeline, "ipc")
    low, high = axes[0].get_ylim()
    if changes:
        high = low + max(high - low, 0.01) * 1.44
    axes[0].fill_between(
        range(len(ipc)), low, plot_values(ipc), color=NAVY, alpha=0.08
    )
    axes[0].set_ylim(low, high)
    if ipc[0]:
        secondary = axes[0].secondary_yaxis(
            "right", functions=(
                lambda value: (value / ipc[0] - 1) * 100,
                lambda value: (value / 100 + 1) * ipc[0],
            ),
        )
        secondary.set_ylabel("% vs first commit")
    timeline_ticks(axes[-1], timeline)
    has_manifest = any(entry["manifest_changed"] for entry in timeline)
    guide_note = "Dashed guides mark changepoints"
    if has_manifest:
        guide_note += " · Violet dotted lines mark manifest changes"
    chart_title(
        figure, "Multi-metric timeline",
        guide_note,
        policy["window_summary"], *policy["window_notes"],
    )
    timeline_badges(figure, axes[0], changes, len(timeline))
    return figure


def heatmap_rows(timeline):
    rows = [
        (name, values) for name, values in matrix_rows(timeline, "ipc")
        if name != OVERALL_ARITH
    ]
    traces = [
        row for row in rows
        if not row[0].startswith("Category: ") and row[0] != OVERALL_GEO
    ]
    note = ""
    if len(rows) > 40 and len(traces) > 30:
        def variance(row):
            values = [value for value in row[1] if value is not None]
            return statistics.pvariance(values) if values else -1

        selected = {
            name for name, _ in sorted(traces, key=variance, reverse=True)[:30]
        }
        rows = [
            row for row in rows if row[0] in selected
            or row[0].startswith("Category: ") or row[0] == OVERALL_GEO
        ]
        note = " · top 30 traces by IPC variance plus summaries"
    return rows, note


def plot_heatmap(plt, timeline, step, policy):
    from matplotlib.colors import LinearSegmentedColormap, TwoSlopeNorm
    from matplotlib.font_manager import FontProperties

    rows, note = heatmap_rows(timeline)
    data = [
        step_values(values) if step else
        [difference(values[0], value, True) for value in values]
        for _, values in rows
    ]
    magnitudes = sorted(
        abs(value) for row in data for value in row if value is not None
    )
    # Clip outliers symmetrically while retaining a scale for all-zero deltas.
    cap = max(0.01, magnitudes[int(0.95 * (len(magnitudes) - 1))]) if (
        magnitudes
    ) else 1
    width = max(12, min(18, 6 + 0.28 * len(timeline)))
    figure, axis = plt.subplots(
        figsize=(width, max(4.8, 2.2 + 0.34 * len(rows))),
        layout="constrained",
    )
    colors = LinearSegmentedColormap.from_list(
        "trace_ipc_change",
        ("#b91c1c", "#fecaca", "#f8fafc", "#99f6e4", TEAL), N=257,
    )
    image = axis.imshow(
        [plot_values(row) for row in data], aspect="auto",
        cmap=colors, norm=TwoSlopeNorm(vmin=-cap, vcenter=0, vmax=cap),
        interpolation="nearest",
    )
    axis.grid(False)
    first_category = next(
        (i for i, (name, _) in enumerate(rows)
         if name.startswith("Category: ")),
        len(rows) - 1,
    )
    for boundary in sorted({first_category, len(rows) - 1} - {0}):
        axis.axhline(boundary - 0.5, color=GUIDE, lw=0.9)
    axis.set_yticks(range(len(rows)), [name for name, _ in rows], fontsize=8)
    timeline_ticks(axis, timeline)
    label = "previous" if step else "first"
    chart_title(
        figure, f"IPC change vs {label} commit{note}", policy["window_summary"]
    )
    figure.colorbar(
        image, ax=axis, label="IPC change (%)", extend="both",
        shrink=0.8, pad=0.02,
    )
    def _srgb_linear(channel):
        return (
            channel / 12.92 if channel <= 0.04045
            else ((channel + 0.055) / 1.055) ** 2.4
        )

    annotate_all = len(rows) <= 22 and len(timeline) <= 18
    threshold = min(1.5, max(0.75, 0.85 * cap))
    font = FontProperties(size=8 if annotate_all else 5.5)
    if not annotate_all:
        figure.canvas.draw()
        renderer = figure.canvas.get_renderer()
        cell_width = axis.bbox.width / len(timeline)
    for row_index, row in enumerate(data):
        for column, value in enumerate(row):
            if value is None or (not annotate_all and abs(value) < threshold):
                continue
            text = f"{value:+.1f}%"
            if not annotate_all:
                label_width, _, _ = renderer.get_text_width_height_descent(
                    text, font, ismath=False
                )
                if label_width + 3 > cell_width:
                    continue
            red, green, blue, _ = image.cmap(image.norm(value))
            luminance = (
                0.2126 * _srgb_linear(red)
                + 0.7152 * _srgb_linear(green)
                + 0.0722 * _srgb_linear(blue)
            )
            axis.text(
                column, row_index, text, ha="center", va="center",
                color="white" if luminance < 0.40 else INK, font=font,
            )
    if not magnitudes:
        axis.text(
            0.5, 0.5, "No comparable IPC values", ha="center",
            transform=axis.transAxes,
        )
    return figure


def plot_topdown(plt, timeline, policy):
    import matplotlib.patheffects as pe

    keys = ("td_retiring", "td_frontend", "td_bad_spec", "td_backend")
    colors = (TEAL, "#2563eb", "#f59e0b", SLATE)
    series = [overall_series(timeline, key) for key in keys]
    figure, axis = plt.subplots(figsize=(14, 5.8), layout="constrained")
    indices = [
        index for index, values in enumerate(zip(*series))
        if all(value is not None for value in values)
    ]
    positive, negative = [0.0] * len(indices), [0.0] * len(indices)
    for key, color, values in zip(keys, colors, series):
        heights = [100 * values[index] for index in indices]
        bottom = [
            high if height >= 0 else low
            for high, low, height in zip(positive, negative, heights)
        ]
        axis.bar(
            indices, heights, bottom=bottom, color=color,
            width=0.76, edgecolor="white", linewidth=0.4,
            label=METRIC_SPECS[key].label,
        )
        for index, height in enumerate(heights):
            stack = positive if height >= 0 else negative
            stack[index] += height
    if not indices:
        axis.text(
            0.5, 0.5, "No complete Topdown metrics", ha="center",
            transform=axis.transAxes,
        )
    axis.set_ylabel("Slots (%)")
    opposite = axis.twinx()
    opposite.grid(False)
    opposite.spines["top"].set_visible(False)
    opposite.spines["left"].set_visible(False)
    opposite.spines["right"].set_visible(True)
    opposite.spines["right"].set_color("#cbd5e1")
    ipc_values = overall_series(timeline, "ipc")
    finite_ipc = [value for value in ipc_values if value is not None]
    line, = opposite.plot(
        plot_values(ipc_values), color=INK,
        label="IPC (GeoMean)", zorder=5,
        path_effects=[
            pe.Stroke(linewidth=3.6, foreground="#ffffffd9"),
            pe.Normal(),
        ],
        **MARKER,
    )
    if finite_ipc:
        lo_i, hi_i = min(finite_ipc), max(finite_ipc)
        pad_i = max((hi_i - lo_i) * 0.14, 0.01)
        opposite.set_ylim(lo_i - pad_i * 0.6, hi_i + pad_i * 1.4)
    handles, _ = axis.get_legend_handles_labels()
    axis.legend(handles=[*handles, line], ncol=5, **LEGEND_ABOVE)
    opposite.set_ylabel("Overall IPC (GeoMean)")
    axis.set_xlim(-0.6, len(timeline) - 0.4)
    timeline_ticks(axis, timeline)
    chart_title(figure, "Topdown evolution", policy["window_summary"])
    return figure


def plot_pair(plt, pair):
    rows = [
        row for row in workload_deltas(*pair, PAIR_METRICS)
        if row["ipc_pct"] is not None
    ]
    note = ""
    if len(rows) > 35:
        rows = sorted(
            rows,
            key=lambda row: (-abs(row["ipc_pct"]), row["workload"]),
        )[:35]
        note = " · 35 most extreme workloads"
    rows.sort(key=lambda row: (row["ipc_pct"], row["workload"]))
    overall = row_deltas(
        pair[0]["summary"]["overall"], pair[1]["summary"]["overall"],
        PAIR_METRICS,
    )
    rows.append({"workload": OVERALL_GEO} | overall)
    figure, axes = plt.subplots(
        1, 5, sharey=True, figsize=(16.5, max(5.0, 2.2 + 0.34 * len(rows))),
        gridspec_kw={"width_ratios": [1.8, 1, 1, 1, 1], "wspace": 0.14},
        layout="constrained",
    )
    y = list(range(len(rows)))
    axes[0].set_yticks(y, [row["workload"] for row in rows], fontsize=8)
    axes[0].invert_yaxis()
    titles = (
        "IPC Change (%)", "Δ Branch MPKI", "Δ mBTB Taken-Miss MPKI",
        "Δ L1I MPKI", "Δ L2-Inst MPKI",
    )
    fields = ("ipc_pct", *(key + "_diff" for key in PAIR_METRICS))
    for column, (axis, field, title) in enumerate(zip(axes, fields, titles)):
        values = [row[field] for row in rows]
        finite = [abs(v) for v in values if v is not None]
        col_max = max(finite, default=0.0)
        if column == 0:
            decimals = 3 if 0 < col_max < 0.05 else 2
        elif col_max == 0:
            decimals = 2
        elif col_max < 0.01:
            decimals = 4
        elif col_max < 0.1:
            decimals = 3
        else:
            decimals = 2
        pos = max((v for v in values if v is not None and v > 0), default=0.0)
        neg = max((-v for v in values if v is not None and v < 0), default=0.0)
        pad_factor = 1.46 if decimals >= 3 else 1.38
        if pos and neg:
            span = pos + neg
            left = -max(neg * pad_factor, span * 0.16)
            right = max(pos * pad_factor, span * 0.16)
        elif pos:
            left = -pos * 0.14
            right = pos * (pad_factor + 0.06)
        elif neg:
            left = -neg * (pad_factor + 0.06)
            right = neg * 0.14
        else:
            left, right = -0.01, 0.01
        axis.set_xlim(left, right)
        axis.set_title(title, fontsize=10)
        axis.axvline(0, color="#475569", lw=0.9)
        if len(rows) > 1:
            axis.axhline(len(rows) - 1.5, color=GUIDE, lw=0.9)
        axis.spines["left"].set_visible(False)
        axis.tick_params(axis="y", length=0)
        axis.locator_params(axis="x", nbins=5)
        for index, value in enumerate(values):
            if value is None:
                continue
            good = value <= 0 if column else value >= 0
            color = NAVY if index == len(rows) - 1 else TEAL if good else CORAL
            axis.barh(index, value, color=color, height=0.64)
            rounded = 0.0 if abs(value) < 0.5 * (10 ** -decimals) else value
            suffix = "%" if column == 0 else ""
            label = (
                f"{0:.{decimals}f}{suffix}" if rounded == 0
                else f"{rounded:+.{decimals}f}{suffix}"
            )
            axis.annotate(
                label, (value, index), xytext=(4 if value >= 0 else -4, 0),
                textcoords="offset points", va="center",
                ha="left" if value >= 0 else "right", fontsize=8,
            )
    base, target = pair
    same_commit = bool(
        base.get("sha") and target.get("sha") and base["sha"] == target["sha"]
    )
    subject = target["subject"]
    if target["pr_number"] and not same_commit:
        subject = re.sub(
            rf"\s*\(#{re.escape(str(target['pr_number']))}\)\s*$",
            "", subject,
        )
        pr = f" · PR #{target['pr_number']}"
    elif same_commit:
        pr = " · same-commit run"
    else:
        pr = ""
    chart_title(
        figure, "Commit pair comparison" + note,
        f"{base['tag']} → {target['tag']}{pr} · {subject}",
    )
    return figure


def plot_facets(plt, timeline, policy):
    rows = matrix_rows(timeline, "ipc")
    categories = [row for row in rows if row[0].startswith("Category: ")]
    rows = (categories + [(OVERALL_GEO, overall_series(timeline, "ipc"))]
            if categories else rows[:-2])
    if not rows:
        rows = [(OVERALL_GEO, overall_series(timeline, "ipc"))]
    columns = min(4, len(rows))
    height = math.ceil(len(rows) / columns)
    figure, axes = plt.subplots(
        height, columns, figsize=(3.8 * columns, 2.8 * height),
        squeeze=False, layout="constrained",
    )
    for axis, (name, values) in zip(axes.flat, rows):
        present = [value for value in values if value is not None]
        if present:
            low, high = min(present), max(present)
            padding = max((high - low) * 0.18, 0.02)
            axis.set_ylim(low - padding, high + padding)
            axis.fill_between(
                range(len(values)), low - padding, plot_values(values),
                color=NAVY, alpha=0.08,
            )
        if values[0] is not None:
            axis.axhline(values[0], color=GUIDE, ls="--", lw=0.9)
        axis.plot(plot_values(values), color=NAVY, **MARKER)
        if values[-1] is not None:
            axis.plot(
                len(values) - 1, values[-1], color=NAVY,
                **(MARKER | {"markersize": 7}),
            )
        delta = difference(values[0], values[-1], True)
        axis.set_title(name.removeprefix("Category: "), loc="left", fontsize=9)
        if delta is not None:
            axis.set_title(
                f"{delta:+.2f}%", loc="right", fontsize=9,
                color=TEAL if delta >= 0 else CORAL,
            )
        axis.set_ylabel("IPC")
        indices = [0] if len(timeline) == 1 else [0, len(timeline) - 1]
        axis.set_xticks(
            indices, [timeline[i]["short"] or timeline[i]["tag"]
                      for i in indices], fontsize=8,
        )
    for axis in list(axes.flat)[len(rows):]:
        axis.set_visible(False)
    chart_title(figure, "Workload or category IPC", policy["window_summary"])
    return figure


def optional_seaborn():
    try:
        import seaborn
    except ImportError:
        return None
    return seaborn


DASHBOARD_RC = {
    "font.family": "sans-serif",
    "font.sans-serif": ["Inter", "DejaVu Sans", "Arial"],
    "font.size": 10, "text.color": INK,
    "figure.titlesize": 13, "figure.titleweight": "bold",
    "axes.titlecolor": INK, "axes.titleweight": "bold",
    "axes.labelcolor": "#334155", "axes.edgecolor": "#cbd5e1",
    "axes.spines.top": False, "axes.spines.right": False,
    "axes.axisbelow": True, "axes.grid": True, "axes.grid.axis": "y",
    "grid.color": "#e2e8f0", "grid.linestyle": "--",
    "xtick.bottom": True, "ytick.left": True,
    "xtick.color": "#475569", "ytick.color": "#475569",
    "xtick.labelsize": 8, "ytick.labelsize": 8,
    "lines.linewidth": 1.8,
    "figure.facecolor": "#ffffff", "axes.facecolor": "#ffffff",
    "savefig.facecolor": "#ffffff",
    "figure.constrained_layout.h_pad": 0.08,
    "figure.constrained_layout.w_pad": 0.08,
    "svg.fonttype": "none",
}


def chart_rc(seaborn_mod):
    rc = {}
    if seaborn_mod is not None:
        if hasattr(seaborn_mod, "plotting_context"):
            rc.update(seaborn_mod.plotting_context("notebook", font_scale=0.95))
        if hasattr(seaborn_mod, "axes_style"):
            rc.update(seaborn_mod.axes_style("whitegrid"))
    rc.update(DASHBOARD_RC)
    return rc


def clean_stale_charts(directory, keep=()):
    """Remove stale managed chart files so old plots never linger across runs."""
    if not directory.is_dir():
        return
    for name in CHART_TITLES:
        for ext in (".png", ".svg"):
            fname = name + ext
            if fname in keep:
                continue
            target = directory / fname
            if target.exists() and not target.is_symlink():
                target.unlink()
    try:
        if not any(directory.iterdir()):
            directory.rmdir()
    except OSError:
        pass


def write_charts(directory, timeline, changes, pair, policy):
    """Render chart files when the optional plotting dependency is present."""
    if not timeline:
        clean_stale_charts(directory)
        return []
    try:
        import matplotlib

        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError as error:
        print(f"Skipping plots: matplotlib unavailable ({error})",
              file=sys.stderr)
        clean_stale_charts(directory)
        return []
    seaborn_mod = optional_seaborn()
    directory.mkdir(parents=True, exist_ok=True)
    builders = {
        "01_multi_metric_timeline": lambda: plot_timeline(
            plt, timeline, changes, policy
        ),
        "02a_step_delta_heatmap": lambda: plot_heatmap(
            plt, timeline, True, policy
        ),
        "02b_cum_delta_heatmap": lambda: plot_heatmap(
            plt, timeline, False, policy
        ),
        "03_topdown_evolution": lambda: plot_topdown(plt, timeline, policy),
        "04_ab_commit_diff": lambda: plot_pair(plt, pair),
        "05_category_small_multiples": lambda: plot_facets(
            plt, timeline, policy
        ),
    }
    images = []
    written = set()
    with plt.rc_context(chart_rc(seaborn_mod)):
        for name, build in builders.items():
            if name == "04_ab_commit_diff" and pair is None:
                continue
            figure = build()
            try:
                if (
                    seaborn_mod is not None
                    and hasattr(seaborn_mod, "despine")
                    and name in {
                        "02a_step_delta_heatmap",
                        "02b_cum_delta_heatmap",
                        "05_category_small_multiples",
                    }
                ):
                    axes_to_despine = (
                        [figure.axes[0]] if name != "05_category_small_multiples"
                        else [ax for ax in figure.axes if ax.get_visible()]
                    )
                    for target_ax in axes_to_despine:
                        seaborn_mod.despine(ax=target_ax, top=True, right=True)
                png_buf = io.BytesIO()
                svg_buf = io.BytesIO()
                figure.savefig(png_buf, format="png", dpi=180)
                figure.savefig(svg_buf, format="svg")
                png_bytes = png_buf.getvalue()
                svg_bytes = svg_buf.getvalue()
                png = directory / (name + ".png")
                svg = directory / (name + ".svg")
                write_bytes_atomic(png, png_bytes)
                write_bytes_atomic(svg, svg_bytes)
                written.update((png.name, svg.name))
            finally:
                plt.close(figure)
            images.append({
                "title": CHART_TITLES[name],
                "src": "data:image/png;base64,"
                + base64.b64encode(png_bytes).decode("ascii"),
            })
    clean_stale_charts(directory, written)
    return images


REPORT_HTML = r"""<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>XS-GEM5 Trace CI</title>
<style>
  :root { color: #0f172a; background: #f1f5f9; color-scheme: light; }
  body { font: 15px Inter, system-ui, sans-serif; margin: 0; }
  main { max-width: 1450px; margin: auto; padding: 2rem; }
  h1 { font-size: clamp(1.7rem, 4vw, 2.5rem); margin: 0 0 1rem; }
  h2 { margin: 0 0 1rem; font-size: 1.2rem; }
  nav, .controls { display: flex; flex-wrap: wrap; gap: .65rem; }
  button, select, input {
    font: inherit; border: 1px solid #cbd5e1; border-radius: .5rem;
    padding: .45rem .65rem; background: white; color: inherit;
  }
  :focus-visible { outline: 2px solid #1d4ed8; outline-offset: 2px; }
  button { cursor: pointer; }
  button[aria-selected="true"], .pill[aria-pressed="true"] {
    background: #1d4ed8; color: white; border-color: #1d4ed8;
  }
  section { margin: 1rem 0; padding: clamp(.8rem, 2vw, 1.4rem);
    background: white; border: 1px solid #e2e8f0; border-radius: .8rem; }
  #kpis, #gallery { display: grid; gap: .75rem; }
  #kpis { grid-template-columns: repeat(auto-fit, minmax(10rem, 1fr)); }
  #gallery { grid-template-columns: 1fr; }
  #gallery.two-columns { grid-template-columns: repeat(2, minmax(0, 1fr)); }
  .section-heading { display: flex; align-items: baseline;
    justify-content: space-between; flex-wrap: wrap; gap: .65rem; }
  .section-heading button { margin-bottom: 1rem; }
  .card { border: 1px solid #e2e8f0; border-radius: .6rem; padding: .8rem; }
  #kpis .card { background: #f8fafc; }
  #kpis .card b { display: block; font-size: 1.3rem; margin-top: .3rem; }
  small, .muted { color: #475569; }
  .notice { background: #eff6ff; border-color: #bfdbfe;
    border-left: 4px solid #1d4ed8; overflow-wrap: anywhere; }
  .notice h2, .notice p { margin: 0; }
  .notice h2 { margin-bottom: .35rem; }
  .notice ul { margin: .35rem 0 0; padding-left: 1.15rem; }
  .pill { border-radius: 2rem; font-size: .85rem; }
  .timeline-wrap { position: relative; margin-top: .8rem; }
  #svg-timeline { display: block; width: 100%; }
  #svg-timeline text { fill: #475569; font-size: 12px; }
  #svg-timeline .timeline-point { cursor: crosshair; }
  .tooltip { position: absolute; z-index: 3; pointer-events: none;
    background: #0f172a; color: white; border-radius: .55rem;
    box-shadow: 0 8px 18px #0f172a33; padding: .65rem .8rem;
    width: max-content; max-width: min(24rem, calc(100% - 2rem));
    overflow-wrap: anywhere; font-size: .85rem; }
  .tooltip .badge { color: #0f172a; }
  .timeline-key { display: flex; flex-wrap: wrap; gap: 1rem;
    font-size: .85rem; color: #475569; }
  .timeline-key span::before { content: ""; display: inline-block;
    width: 1.35rem; margin-right: .4rem; vertical-align: middle;
    border-top: 2px dashed #94a3b8; }
  .timeline-key span + span::before { border-top: 2px dotted #7c3aed; }
  .scroll { overflow: auto; max-height: 65vh; margin: 0.85rem 0; }
  table { border-collapse: separate; border-spacing: 0; width: 100%;
    font-variant-numeric: tabular-nums; }
  th, td { text-align: right; white-space: nowrap; padding: .4rem .65rem;
    border-bottom: 1px solid #e6ebf2; }
  th { background: #edf2f8; }
  table th { position: sticky; top: 0; z-index: 1; }
  table th button { border: 0; background: transparent; padding: .1rem; }
  #matrix tr > :first-child { position: sticky; left: 0; z-index: 1; }
  #matrix tr > th:first-child { z-index: 2; }
  td:first-child, th:first-child { text-align: left; background: #f8fafc; }
  tr.summary td { font-weight: 650; }
  .delta-cell { min-width: 6.6rem; }
  .delta-track { position: relative; height: .42rem; margin-top: .15rem;
    border-radius: .25rem; background: #f1f5f9; }
  .delta-track::after { content: ""; position: absolute; left: 50%;
    top: 0; height: 100%; border-left: 1px solid #64748b; }
  .delta-bar { position: absolute; height: 100%; border-radius: .25rem; }
  article + article { margin-top: 1rem; }
  article p { margin: .6rem 0; overflow-wrap: anywhere; }
  .badge { background: #e4ebf8; border-radius: .35rem; padding: .15rem .4rem; }
  .span { color: #1e3a8a; background: #eff6ff; padding: .45rem .6rem;
    border-radius: .4rem; width: fit-content; }
  figure { margin: 0; min-width: 0; border: 1px solid #e2e8f0;
    border-radius: .6rem; overflow: hidden; }
  .chart-zoom { display: block; width: 100%; border: 0; border-radius: 0;
    padding: 0; cursor: zoom-in; }
  .chart-zoom:focus-visible { outline-offset: -3px; }
  .chart-zoom img { display: block; width: 100%; height: auto; }
  figcaption { font-weight: 600; padding: .65rem .9rem; background: #f8fafc;
    border-top: 1px solid #e2e8f0; }
  #lightbox { box-sizing: border-box; width: 100vw; height: 100dvh;
    max-width: none; max-height: none; padding: 0; border: 0;
    background: transparent; color: white; }
  #lightbox::backdrop { background: #020617e6; }
  .lightbox-stage { display: grid; justify-items: center; gap: .5rem;
    width: fit-content; max-width: 100%; margin: auto; padding: .75rem; }
  .lightbox-stage img { display: block; max-width: calc(100vw - 1.5rem);
    max-height: calc(100dvh - 5rem); object-fit: contain; }
  #lightbox-close { justify-self: end; color: #0f172a; }
  @media (max-width: 680px) {
    main { padding: 1rem; }
    #gallery.two-columns { grid-template-columns: 1fr; }
    #gallery-toggle { display: none; }
  }
</style>
</head>
<body><main>
<h1>XS-GEM5 Trace CI</h1>
<nav id="tabs" role="tablist" aria-label="Trace suites"></nav>
<div id="suite-panel" role="tabpanel">
<section id="kpis" aria-label="Suite metrics"></section>
<section class="notice" aria-labelledby="window-title">
<h2 id="window-title">Window policy</h2>
<div id="window-policy"></div>
</section>
<section aria-labelledby="timeline-title"><h2 id="timeline-title">
Commit timeline</h2>
<div class="controls" id="timeline-metrics" aria-label="Timeline metric"></div>
<div class="timeline-wrap">
<svg id="svg-timeline" role="group" aria-label="Commit metrics"></svg>
<div id="timeline-tooltip" class="tooltip" role="tooltip" hidden></div>
</div>
<div class="timeline-key">
<span>Changepoint</span><span>Manifest change</span>
</div>
</section>
<section id="ab-compare"><h2>Commit comparison</h2>
<div class="controls">
<label>Base <select id="compare-base"></select></label>
<label>Target <select id="compare-target"></select></label>
</div>
<p id="compare-note" class="muted" aria-live="polite" hidden></p>
<div class="scroll"><table id="compare-table"></table></div>
</section>
<section><h2>Commit × workload</h2>
<div class="controls">
<label>Metric <select id="metric"></select></label>
<label>Workload <input id="search" type="search"></label>
<button id="download" type="button">Download CSV</button>
</div>
<p id="matrix-note"></p>
<div class="scroll"><table id="matrix"></table></div>
</section>
<section><h2>Changepoints</h2><div id="changes"></div></section>
<section>
<div class="section-heading"><h2>Charts</h2>
<button id="gallery-toggle" type="button" aria-controls="gallery"
  aria-pressed="false">1-Column Full Width</button></div>
<div id="gallery"></div>
</section>
</div>
</main>
<dialog id="lightbox" aria-label="Full-resolution chart">
<div class="lightbox-stage">
<button id="lightbox-close" type="button" autofocus>Close chart</button>
<img id="lightbox-image" alt="">
</div>
</dialog>
<script type="application/json" id="report-data">__DATA__</script>
<script>
"use strict";
const report = JSON.parse(document.getElementById("report-data").textContent);
const find = id => document.getElementById(id);
const node = (tag, value) => {
  const element = document.createElement(tag);
  if (value != null) element.textContent = value;
  return element;
};
const fixed = (value, digits = 4) => value == null ? "—" :
  value.toFixed(digits);
const signed = value => value == null ? "—" :
  signedValue(value) + "%";
const signedValue = value => (value >= 0 ? "+" : "") + fixed(value, 2);
function delta(before, after, percent = false) {
  if (before == null || after == null || (percent && before === 0)) {
    return null;
  }
  const value = percent ? (after / before - 1) * 100 : after - before;
  return Number.isFinite(value) ? value : null;
}
const triggers = {
  overall_ipc_pct: "Overall IPC",
  max_abs_workload_ipc_pct: "Workload IPC",
  branch_mpki_diff: "Branch MPKI",
  mbtb_taken_miss_mpki_diff: "mBTB Taken-Miss MPKI",
  l1i_mpki_diff: "L1I MPKI",
};
let active = Object.keys(report.suites)[0];
let sortColumn = null;
let sortDirection = 1;
let timelineMetric = "ipc";
let compareSort = {column: 0, direction: -1};
let compareDirty = false;
const timelineMetrics = {
  ipc: "IPC (GeoMean)",
  branch_mpki: "Branch MPKI",
  mbtb_taken_miss_mpki: "mBTB Taken-Miss MPKI",
  l1i_mpki: "L1I MPKI",
  l1d_mpki: "L1D MPKI",
  l2_inst_mpki: "L2-Inst MPKI",
  td_frontend: "Frontend Bound",
  host_kips: "Host KIPS",
};
const compareMetrics = [
  ["ipc", "IPC %"],
  ["branch_mpki", "Δ Branch MPKI"],
  ["mbtb_taken_miss_mpki", "Δ mBTB MPKI"],
  ["l1i_mpki", "Δ L1I MPKI"],
  ["l2_inst_mpki", "Δ L2-Inst MPKI"],
];

function svgNode(tag, attributes, label) {
  // The namespace identifies SVG elements and makes no network request.
  const element = document.createElementNS("http:" + "//www.w3.org/2000/svg",
    tag);
  for (const [key, value] of Object.entries(attributes)) {
    element.setAttribute(key, value);
  }
  if (label != null) element.textContent = label;
  return element;
}

function paintTimeline() {
  const suite = report.suites[active];
  const svg = find("svg-timeline"), tooltip = find("timeline-tooltip");
  const width = Math.max(svg.clientWidth, 240), height = 262;
  const left = 64, right = width - 28, top = 18, bottom = height - 38;
  const values = suite.commits.map(entry => entry.overall[timelineMetric]);
  const present = values.filter(value => value != null);
  svg.replaceChildren();
  svg.setAttribute("viewBox", `0 0 ${width} ${height}`);
  svg.setAttribute("height", height);
  tooltip.hidden = true;
  if (!present.length) {
    svg.append(svgNode("text", {
      x: width / 2, y: height / 2, "text-anchor": "middle",
    }, suite.commits.length ? "No values for this metric." :
      "No matching archives."));
    return;
  }
  const min = Math.min(...present), max = Math.max(...present);
  const padding = (max - min) * .12 || Math.abs(min) * .05 || .01;
  const low = min - padding, high = max + padding;
  const last = suite.commits.length - 1;
  const x = index => last ? left + index / last * (right - left) :
    (left + right) / 2;
  const y = value => bottom - (value - low) / (high - low) * (bottom - top);
  const line = (x1, y1, x2, y2, stroke, dash = "") => svg.append(
    svgNode("line", {x1, y1, x2, y2, stroke, "stroke-dasharray": dash})
  );
  for (let i = 0; i <= 4; i++) {
    const value = low + (high - low) * i / 4;
    const ordinate = y(value);
    line(left, ordinate, right, ordinate, "#e2e8f0", "4 4");
    const label = timelineMetric === "td_frontend" ?
      (value * 100).toPrecision(3) + "%" : Number(value.toPrecision(4));
    svg.append(svgNode("text", {
      x: left - 8, y: ordinate + 4, "text-anchor": "end",
    }, label));
  }
  const intervals = Math.min(last, Math.max(1, Math.floor((right-left)/95)));
  for (let i = 0; i <= intervals; i++) {
    const index = intervals ? Math.round(i * last / intervals) : 0;
    const entry = suite.commits[index];
    svg.append(svgNode("text", {
      x: x(index), y: bottom + 22, "text-anchor": "middle",
    }, entry.date ? entry.date.slice(5) : "Run " + (index + 1)));
  }
  suite.changes.forEach(item =>
    line(x(item.index), top, x(item.index), bottom, "#94a3b8", "6 4"));
  suite.commits.forEach((entry, index) => {
    if (entry.manifest_changed) {
      line(x(index), top, x(index), bottom, "#7c3aed", "2 3");
    }
  });
  let points = [];
  function finishSegment() {
    if (points.length > 1) {
      svg.append(svgNode("polyline", {
        points: points.join(" "), fill: "none", stroke: "#1d4ed8",
        "stroke-width": 2.25, "stroke-linejoin": "round",
      }));
    }
    points = [];
  }
  values.forEach((value, index) => {
    if (value == null) finishSegment();
    else points.push(x(index) + "," + y(value));
  });
  finishSegment();

  values.forEach((value, index) => {
    if (value == null) return;
    const entry = suite.commits[index];
    const info = timelineMetrics[timelineMetric];
    const ipc = timelineMetric === "ipc";
    const step = delta(values[index - 1], value, ipc);
    const pr = entry.pr_number ? "#" + entry.pr_number : "";
    const valueText = info + " · " + value;
    const stepText = "Step Δ " + (ipc ? signed(step) :
      (step == null ? "—" : (step >= 0 ? "+" : "") + step.toPrecision(6)));
    const group = svgNode("g", {
      tabindex: 0, class: "timeline-point",
      "aria-label": [entry.sha || entry.tag, entry.date, pr, entry.subject,
        valueText, stepText].filter(Boolean).join(" · "),
    });
    const dot = svgNode("circle", {
      cx: x(index), cy: y(value), r: 4.5, fill: "#1d4ed8",
      stroke: "white", "stroke-width": 1.2,
    });
    group.append(dot, svgNode("circle", {
      cx: x(index), cy: y(value), r: 9, fill: "transparent",
    }));
    const show = () => {
      const heading = node("div", entry.date);
      if (pr) {
        const badge = node("span", pr);
        badge.className = "badge";
        heading.append(" ", badge);
      }
      tooltip.replaceChildren(heading, node("div", entry.sha || entry.tag),
        node("div", entry.subject), node("strong", valueText),
        node("div", stepText));
      tooltip.hidden = false;
      const offset = Math.min(x(index) + 12, width - tooltip.offsetWidth);
      tooltip.style.left = Math.max(0, offset) + "px";
      const above = y(value) - tooltip.offsetHeight - 12;
      tooltip.style.top = (above >= 0 ? above : y(value) + 12) + "px";
      dot.setAttribute("r", 6);
    };
    const hide = () => {
      tooltip.hidden = true;
      dot.setAttribute("r", 4.5);
    };
    group.onpointerenter = group.onfocus = show;
    group.onpointerleave = group.onblur = hide;
    svg.append(group);
  });
}

function paintComparison() {
  const suite = report.suites[active];
  const base = Number(find("compare-base").value);
  const target = Number(find("compare-target").value);
  const table = find("compare-table"), note = find("compare-note");
  if (suite.diff_pair_error && !compareDirty) {
    table.replaceChildren();
    note.textContent = suite.diff_pair_error;
    note.hidden = false;
    return;
  }
  if (suite.commits.length < 2) {
    table.replaceChildren();
    note.textContent = "At least two archives are required.";
    note.hidden = false;
    return;
  }
  const rows = new Map();
  const overall = [];
  compareMetrics.forEach(([key], column) => {
    const ipc = column === 0;
    const matrix = suite.matrices[key];
    const summary = matrix.at(ipc ? -2 : -1)[1];
    overall.push(delta(summary[base], summary[target], ipc));
    for (const [name, values] of matrix.slice(0, ipc ? -2 : -1)) {
      if (name.startsWith("Category: ")) continue;
      if (ipc && values[base] != null && values[target] != null) {
        rows.set(name, []);
      }
      if (rows.has(name)) {
        rows.get(name)[column] = delta(values[base], values[target], ipc);
      }
    }
  });
  const sorted = [...rows.entries()].sort(([nameA, a], [nameB, b]) => {
    const {column, direction} = compareSort;
    if (column === -1) return direction * nameA.localeCompare(nameB);
    const x = a[column], y = b[column];
    if (x == null) return y == null ? nameA.localeCompare(nameB) : 1;
    if (y == null) return -1;
    return direction * (x - y) || nameA.localeCompare(nameB);
  });
  sorted.push(["Overall (GeoMean)", overall]);
  const limits = compareMetrics.map((_, column) =>
    sorted.reduce((max, [, values]) =>
      Math.max(max, Math.abs(values[column] ?? 0)), 0));
  const head = node("thead"), header = node("tr"), body = node("tbody");
  ["Workload", ...compareMetrics.map(([, label]) => label)]
    .forEach((label, index) => {
      const cell = node("th"), button = node("button", label);
      const column = index - 1;
      cell.scope = "col";
      if (compareSort.column === column) {
        cell.setAttribute("aria-sort", compareSort.direction > 0 ?
          "ascending" : "descending");
      }
      button.onclick = () => {
        const direction = compareSort.column === column ?
          -compareSort.direction : column < 0 ? 1 : -1;
        compareSort = {column, direction};
        paintComparison();
        table.tHead.rows[0].cells[index].firstChild.focus();
      };
      cell.append(button);
      header.append(cell);
    });
  head.append(header);
  sorted.forEach(([name, values], index) => {
    const row = node("tr"), isOverall = index === sorted.length - 1;
    if (isOverall) row.className = "summary";
    row.append(node("td", name));
    compareMetrics.forEach((_, column) => {
      const value = values[column];
      const text = value == null ? "—" :
        column === 0 ? signed(value) : signedValue(value);
      const cell = node("td", text);
      cell.className = "delta-cell";
      if (value) {
        const track = node("div"), bar = node("div");
        track.className = "delta-track";
        track.setAttribute("aria-hidden", "true");
        bar.className = "delta-bar";
        const width = Math.abs(value) / limits[column] * 50;
        const better = column === 0 ? value > 0 : value < 0;
        bar.style.width = width + "%";
        bar.style.left = (value < 0 ? 50 - width : 50) + "%";
        bar.style.background = isOverall ? "#1d4ed8" :
          better ? "#0f766e" : "#dc2626";
        track.append(bar);
        cell.append(track);
      }
      row.append(cell);
    });
    body.append(row);
  });
  table.replaceChildren(head, body);
  note.textContent = "No workloads are shared by these archives.";
  note.hidden = rows.size > 0;
}

function setComparison(suite) {
  compareDirty = false;
  const count = suite.commits.length, lastChange = suite.changes.at(-1);
  const pair = suite.diff_pair_indices;
  const base = Array.isArray(pair) && pair.length === 2 ? pair[0] :
    lastChange ? lastChange.index - 1 : 0;
  const target = Array.isArray(pair) && pair.length === 2 ? pair[1] :
    lastChange ? lastChange.index : count - 1;
  for (const [id, index] of [["compare-base", base],
    ["compare-target", target]]) {
    const select = find(id);
    select.replaceChildren(...suite.commits.map((entry, i) => {
      const pr = entry.pr_number ? " · #" + entry.pr_number : "";
      const option = node("option", entry.tag + pr);
      option.value = i;
      return option;
    }));
    select.disabled = count < 2;
    select.value = index;
  }
  compareSort = {column: 0, direction: -1};
  paintComparison();
}

function paintMatrix() {
  const suite = report.suites[active];
  const metric = find("metric").value;
  const selected = suite.matrices[metric];
  const query = find("search").value.toLowerCase();
  const rows = selected.filter(row => row[0].toLowerCase().includes(query));
  if (sortColumn === -1) {
    rows.sort((a, b) => sortDirection * a[0].localeCompare(b[0]));
  } else if (sortColumn != null) {
    rows.sort((a, b) => {
      const x = a[1][sortColumn], y = b[1][sortColumn];
      if (x == null) return y == null ? 0 : 1;
      if (y == null) return -1;
      return sortDirection * (x - y);
    });
  }
  find("matrix-note").textContent = suite.commits.length ?
    "Cell shading shows the change from the preceding commit." :
    "No matching archives.";
  const columns = ["Workload", ...suite.commits.map(entry => entry.tag)];
  const head = node("thead"), header = node("tr"), body = node("tbody");
  columns.forEach((label, index) => {
    const cell = node("th"), button = node("button", label);
    cell.scope = "col";
    const column = index - 1;
    if (index) {
      const entry = suite.commits[column];
      button.title = [
        entry.subject, entry.pr_number && "#" + entry.pr_number,
        entry.manifest_changed && "Manifest changed",
        entry.scorable_count + "/" + entry.expected_count + " scorable",
      ].filter(Boolean).join(" · ");
    }
    if (sortColumn === column) {
      cell.setAttribute("aria-sort", sortDirection === 1 ?
        "ascending" : "descending");
    }
    button.onclick = () => {
      sortDirection = sortColumn === column ? -sortDirection : 1;
      sortColumn = column;
      paintMatrix();
      find("matrix").tHead.rows[0].cells[index].firstChild.focus();
    };
    cell.append(button);
    header.append(cell);
  });
  head.append(header);
  rows.forEach(([name, values]) => {
    const row = node("tr");
    if (name.startsWith("Overall") || name.startsWith("Category: ")) {
      row.className = "summary";
    }
    row.append(node("td", name));
    values.forEach((value, index) => {
      const info = report.metrics[metric];
      const cell = node("td", metric === "step_delta_ipc_pct" ?
        signed(value) : fixed(value, info.digits));
      const previous = values[index - 1];
      const delta = metric === "step_delta_ipc_pct" ? value :
        (previous != null && value != null ? value - previous : null);
      if (delta) {
        const better = info.higher ? delta > 0 : delta < 0;
        const scale = metric === "step_delta_ipc_pct" ? 1 :
          Math.max(Math.abs(previous) * .01, .01);
        const alpha = Math.min(.35, .09 + Math.abs(delta) / scale * .05);
        cell.style.backgroundColor = better ? "rgba(54,156,110," + alpha +
          ")" : "rgba(203,72,70," + alpha + ")";
      }
      row.append(cell);
    });
    body.append(row);
  });
  find("matrix").replaceChildren(head, body);
  find("download").onclick = () => {
    const safeCsv = value => {
      const text = String(value ?? "");
      return /^[=+\-@\t\r]/.test(text) ? "'" + text : text;
    };
    const quote = (value, isText) => '"' + (isText ? safeCsv(value) :
      String(value ?? "")).replace(/"/g, '""') + '"';
    const contents = [
      columns.map(col => quote(col, true)).join(","),
      ...rows.map(([n, v]) =>
        [quote(n, true), ...v.map(val => quote(val, false))].join(",")
      ),
    ].join("\r\n");
    const url = URL.createObjectURL(new Blob([contents], {type: "text/csv"}));
    const link = node("a");
    link.href = url;
    link.download = active + "_" + metric + "_matrix.csv";
    link.click();
    setTimeout(() => URL.revokeObjectURL(url), 0);
  };
}

function paintSuite() {
  const suite = report.suites[active];
  const commits = suite.commits;
  const overall = index => commits.at(index)?.overall ?? {};
  const latest = overall(-1);
  const cards = [
    ["Matched commits", commits.filter(entry => !entry.extra_run).length],
    ["Skipped side-branch runs", suite.skipped.skipped_side_branch],
    ["Latest IPC (GeoMean)", fixed(latest.ipc),
      signed(delta(overall(0).ipc, latest.ipc, true)) + " vs start · " +
      signed(commits.length > 1 ? delta(overall(-2).ipc, latest.ipc, true) :
        null) + " vs previous"],
    ["Latest Branch MPKI", fixed(latest.branch_mpki)],
    ["Latest L1I MPKI", fixed(latest.l1i_mpki)],
    ["Detected changepoints", suite.changes.length],
  ];
  find("kpis").replaceChildren(...cards.map(([title, value, hint]) => {
    const card = node("div");
    card.className = "card";
    card.append(node("span", title), node("b", value));
    if (hint) card.append(node("small", hint));
    return card;
  }));
  const policy = find("window-policy");
  policy.replaceChildren();
  if (suite.window_summary) {
    const summary = node("p");
    summary.append(node("strong", suite.window_summary));
    policy.append(summary);
  }
  if (suite.window_notes.length) {
    const notes = node("ul");
    notes.append(...suite.window_notes.map(note => node("li", note)));
    policy.append(notes);
  }
  if (suite.unverified_runs?.length) {
    policy.append(node("p", "Unverified ad-hoc source: " +
      suite.unverified_runs.join(", ")));
  }
  if (!policy.childElementCount) {
    policy.append(node("p", "No window policy recorded."));
  }
  find("changes").replaceChildren(...suite.changes.map(item => {
    const card = node("article");
    card.className = "card";
    card.append(node("b", item.base + " → " + item.target));
    const tip = node("p", "Target commit · " + item.subject);
    if (item.attribution_kind === "same_commit") {
      const span = node("p");
      span.className = "span";
      span.append(node("strong",
        "Same-commit run comparison (0 intervening commits)"));
      card.append(span);
    } else if (item.attribution_kind === "cross_branch") {
      const span = node("p");
      span.className = "span";
      span.append(node("strong", "Cross-branch / unlinked run comparison"));
      card.append(span);
    } else if (item.intervening_commits > 1) {
      const prs = item.intervening_prs.map(pr => "#" + pr).join(", ");
      const span = node("p");
      span.className = "span";
      span.append(node("strong", "Span: " + item.intervening_commits +
        " commits" + (prs ? " (PRs " + prs + ")" : "")));
      card.append(span);
    } else if (item.pr_number) {
      const badge = node("span", "#" + item.pr_number);
      badge.className = "badge";
      tip.append(" ", badge);
    }
    card.append(tip, node("p", item.commit || item.target));
    card.append(node("p", item.reasons.map(key => triggers[key]).join(", ")));
    if (item.overall_comparable != null && !item.overall_comparable &&
        item.comparability_notes?.length) {
      card.append(node("p", "Partial comparability: " +
        item.comparability_notes.join("; ")));
    }
    if (item.top_workloads.length) {
      const list = node("ul");
      item.top_workloads.forEach(row => {
        const text = row.workload + " · IPC " + signed(row.ipc_pct) +
          " · ΔBranch " + fixed(row.branch_mpki_diff) +
          " · ΔmBTB " + fixed(row.mbtb_taken_miss_mpki_diff) +
          " · ΔL1I " + fixed(row.l1i_mpki_diff);
        list.append(node("li", text));
      });
      card.append(list);
    }
    return card;
  }));
  if (!suite.changes.length) {
    find("changes").append(node("p", "No changepoints detected."));
  }
  find("gallery").replaceChildren(...suite.images.map(chart => {
    const figure = node("figure"), img = node("img");
    const zoom = node("button");
    zoom.type = "button";
    zoom.className = "chart-zoom";
    zoom.setAttribute("aria-label", "Enlarge " + chart.title);
    img.src = chart.src;
    img.alt = chart.title;
    img.loading = "lazy";
    zoom.append(img);
    zoom.onclick = () => {
      const fullImage = find("lightbox-image");
      fullImage.src = chart.src;
      fullImage.alt = chart.title;
      find("lightbox").showModal();
    };
    figure.append(zoom, node("figcaption", chart.title));
    return figure;
  }));
  find("gallery-toggle").disabled = suite.images.length < 2;
  if (!suite.images.length) {
    find("gallery").append(node("p", "No charts available."));
  }
  for (const button of find("tabs").children) {
    const selected = button.textContent === active;
    button.setAttribute("aria-selected", selected);
    button.tabIndex = selected ? 0 : -1;
  }
  sortColumn = null;
  sortDirection = 1;
  paintTimeline();
  setComparison(suite);
  paintMatrix();
}

const tabsNav = find("tabs");
const suiteNames = Object.keys(report.suites);
suiteNames.forEach((name, index) => {
  const tab = node("button", name);
  tab.type = "button";
  tab.setAttribute("role", "tab");
  tab.setAttribute("aria-controls", "suite-panel");
  tab.onclick = () => { active = name; paintSuite(); };
  tab.onkeydown = event => {
    let next = null;
    if (event.key === "ArrowRight") next = (index + 1) % suiteNames.length;
    else if (event.key === "ArrowLeft") next = (index - 1 + suiteNames.length) % suiteNames.length;
    else if (event.key === "Home") next = 0;
    else if (event.key === "End") next = suiteNames.length - 1;
    if (next == null) return;
    event.preventDefault();
    active = suiteNames[next];
    paintSuite();
    tabsNav.children[next].focus();
  };
  tabsNav.append(tab);
});
for (const [key, info] of Object.entries(report.metrics)) {
  const option = node("option", info.label);
  option.value = key;
  find("metric").append(option);
}
find("metric").onchange = paintMatrix;
find("search").oninput = paintMatrix;
for (const [key, label] of Object.entries(timelineMetrics)) {
  const pill = node("button", label);
  pill.className = "pill";
  pill.type = "button";
  pill.setAttribute("aria-pressed", key === timelineMetric);
  pill.onclick = () => {
    timelineMetric = key;
    for (const button of find("timeline-metrics").children) {
      button.setAttribute("aria-pressed", button === pill);
    }
    paintTimeline();
  };
  find("timeline-metrics").append(pill);
}
find("compare-base").onchange = find("compare-target").onchange = () => {
  compareDirty = true;
  paintComparison();
};
find("gallery-toggle").onclick = () => {
  const grid = find("gallery").classList.toggle("two-columns");
  const button = find("gallery-toggle");
  button.setAttribute("aria-pressed", grid);
  button.textContent = grid ? "2-Column Grid" : "1-Column Full Width";
};
const lightbox = find("lightbox");
find("lightbox-close").onclick = () => lightbox.close();
lightbox.onclick = event => {
  if (event.target === lightbox) lightbox.close();
};
lightbox.onclose = () => find("lightbox-image").removeAttribute("src");
window.addEventListener("resize", paintTimeline);
paintSuite();
</script>
</body></html>
"""


def suite_payload(
    timeline, changes, skipped, images, pair_indices=None, pair_error=None
):
    matrices = {
        key: matrix_rows(timeline, key) for key in HTML_METRICS
        if key != STEP_IPC
    }
    matrices[STEP_IPC] = [
        (name, step_values(values)) for name, values in matrices["ipc"]
    ]
    commits = []
    unverified_runs = []
    for entry in timeline:
        summary = entry["summary"]
        if not summary.get("verified_source", True):
            unverified_runs.append(entry["tag"])
        commits.append(
            {key: value for key, value in entry.items() if key != "summary"}
            | {key: summary[key] for key in (
                "overall", "scorable_count", "expected_count", "archive_name",
            )}
        )
    return {
        "commits": commits, "matrices": matrices, "changes": changes,
        "skipped": skipped, "images": images,
        "diff_pair_indices": pair_indices,
        "diff_pair_error": pair_error,
        "unverified_runs": unverified_runs,
    }


def write_html(path, suites):
    metrics = {}
    for key in HTML_METRICS:
        if key == STEP_IPC:
            metrics[key] = {
                "label": "Step IPC change (%)", "digits": 2, "higher": True,
            }
        else:
            spec = METRIC_SPECS[key]
            metrics[key] = {
                "label": spec.label, "digits": int(spec.fmt[1:-1]),
                "higher": spec.higher_is_better,
            }
    data = json.dumps(
        {"suites": suites, "metrics": metrics}, allow_nan=False,
        separators=(",", ":"), ensure_ascii=False,
    )
    # Preserve literal metadata as text even inside an HTML script element.
    data = data.replace("<", r"\u003c").replace("://", r"\u003a//")
    write_text_atomic(path, REPORT_HTML.replace("__DATA__", data))


def run_suite(args, suite):
    """Use the existing performance runner and capture its archive output."""
    if not resolve_benchmark(suite).trace_format:
        raise ValueError(f"not a trace benchmark: {suite}")
    command = [
        sys.executable, "-m", "util.xs_scripts.ci.run_perf_ci",
        "--benchmark-type", suite, "--repo", str(args.repo),
        "--config-path", args.config_path, "--build-type", args.build_type,
        "--specific-benchmarks=" + args.specific_benchmarks,
        "--extra-args=" + args.extra_args,
        "--archive-root", str(args.out_dir.resolve() / "local_runs"),
    ]
    env = os.environ.copy()
    for key in ("PERF_INPUTS", "GITHUB_OUTPUT", "GITHUB_STEP_SUMMARY"):
        env.pop(key, None)
    if args.dry_run:
        command.append("--dry-run")
        print(f"Dry run: {shlex.join(command)}", flush=True)
        subprocess.run(command, env=env, check=True)
        return None
    with TemporaryDirectory() as temporary:
        output = Path(temporary) / "ci-output"
        env["GITHUB_OUTPUT"] = str(output)
        result = subprocess.run(command, env=env, check=False)
        if output.is_file():
            for line in output.read_text(encoding="utf-8").splitlines():
                key, _, value = line.partition("=")
                if key == "archive":
                    if result.returncode:
                        print(
                            f"{suite} runner exited {result.returncode}; "
                            "including the available archive",
                            file=sys.stderr,
                        )
                    return Path(value)
        raise ValueError(f"{suite} runner produced no archive")


def parse_extra_runs(specifications, suites):
    runs = {suite: [] for suite in suites}
    for specification in specifications:
        label, sep, value = specification.partition("=")
        if not label.strip() or not sep or not value:
            raise ValueError("expected --extra-run LABEL=PATH")
        path = Path(value).expanduser().resolve()
        if not path.is_dir():
            raise ValueError(f"extra run is not a directory: {path}")
        suite = parse_metadata(path).get("benchmark_type") or (
            suites[0] if len(suites) == 1 else path.parent.name
        )
        if suite not in runs:
            raise ValueError(
                f"cannot assign extra run {label!r} to a requested suite"
            )
        runs[suite].append((label, path))
    return runs


def suite_timeline(
    args, suite, lineage, first_parents, extra, config_name="kmhv3"
):
    def load(path, allowed=None):
        return load_or_parse_archive(
            path, suite, cache_dir=None if args.no_cache else args.cache_dir,
            use_cache=not args.no_cache, allowed_traces=allowed,
        )

    timeline, skipped = match_archives(
        args.archive_root / suite, lineage, load, first_parents,
        args.base_branch, config_name, args.extra_args,
        args.ignore_extra_args, repo=args.repo,
    )
    tags = {entry["tag"] for entry in timeline}
    for label, path in extra:
        if label in tags:
            raise ValueError(f"duplicate timeline label for {suite}: {label}")
        timeline.append(extra_commit(args.repo, label, load(path)))
        tags.add(label)
    mark_manifest_changes(timeline)
    if args.common_only and timeline:
        common = set.intersection(
            *(set(entry["summary"]["traces"]) for entry in timeline)
        )
        if not common:
            print(f"{suite}: no traces common to all runs", file=sys.stderr)
        # Use the already loaded rows, including when disk caching is disabled.
        for entry in timeline:
            summary = entry["summary"]
            entry["summary"] = filter_summary(summary, common, suite)
    return timeline, skipped


def default_repo():
    for path in Path(__file__).resolve().parents:
        if (path / ".git").exists():
            return path
    return Path.cwd()


def positive_int(value):
    number = int(value)
    if number <= 0:
        raise argparse.ArgumentTypeError("expected a positive integer")
    return number


def threshold(value):
    number = float(value)
    if not math.isfinite(number) or number < 0:
        raise argparse.ArgumentTypeError("expected a finite nonnegative value")
    return number


def argument_parser():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--suites", default="trace-google-0.3c,trace-cbp-0.3c")
    parser.add_argument("--repo", type=Path, default=default_repo())
    parser.add_argument("--ref", default="HEAD")
    parser.add_argument("--base-branch", default="origin/xs-dev")
    parser.add_argument("--max-commits", type=positive_int, default=50)
    parser.add_argument("--since", help="Git rev-list date filter")
    parser.add_argument("--archive-root", type=Path, default=ARCHIVES)
    parser.add_argument(
        "--config", default=None,
        help="Archive config stem (defaults to --config-path stem under "
             "--run, else kmhv3)",
    )
    parser.add_argument("--extra-args", default="", help="Exact archive flags")
    parser.add_argument("--ignore-extra-args", action="store_true")
    parser.add_argument("--extra-run", action="append", default=[],
                        metavar="LABEL=PATH")
    parser.add_argument("--suite-note", action="append", default=[],
                        metavar="SUITE=TEXT")
    parser.add_argument("--diff-pair", nargs=2, metavar=("BASE", "TARGET"))
    parser.add_argument("--common-only", action="store_true")
    parser.add_argument("--ipc-threshold", type=threshold, default=0.2)
    parser.add_argument(
        "--workload-ipc-threshold", type=threshold, default=1.0
    )
    parser.add_argument("--mpki-threshold", type=threshold, default=0.05)
    parser.add_argument("--l1i-threshold", type=threshold, default=0.15)
    parser.add_argument(
        "--cache-dir", type=Path,
        default=Path("~/.cache/xs-gem5-trace-ci").expanduser(),
    )
    parser.add_argument("--no-cache", action="store_true")
    parser.add_argument("--no-plots", action="store_true")
    parser.add_argument(
        "--out-dir", type=Path, default=Path("trace_dashboard_out")
    )
    parser.add_argument("--run", action="store_true",
                        help="Append new runs from the selected checkout")
    parser.add_argument("--dry-run", action="store_true",
                        help="Validate runner commands and exit")
    parser.add_argument("--config-path", default="configs/example/kmhv3.py")
    parser.add_argument("--build-type", default="fast")
    parser.add_argument("--specific-benchmarks", default="")
    return parser


def preflight_run_args(args):
    ensure_not_shallow(args.repo)
    ref_sha = commit_sha(args.repo, args.ref)
    base_sha = commit_sha(args.repo, args.base_branch)
    if args.run and commit_sha(args.repo, "HEAD") != ref_sha:
        raise ValueError("--run requires the requested ref to be checked out")
    run_config = re.sub(
        r"[^A-Za-z0-9._-]", "_", Path(args.config_path).stem
    )
    config_name = (
        args.config if args.config is not None
        else (run_config if args.run else "kmhv3")
    )
    if args.run and args.config is not None and args.config != run_config:
        print(
            f"Warning: --run uses config {run_config!r} while filtering "
            f"archives for --config {args.config!r}",
            file=sys.stderr,
        )
    return ref_sha, base_sha, config_name


def build_dashboard(args, suites, ref_sha=None, base_sha=None, config_name=None):
    extra = parse_extra_runs(args.extra_run, suites)
    notes = {suite: [] for suite in suites}
    for specification in args.suite_note:
        suite, _, note = specification.partition("=")
        if suite not in notes or not note.strip():
            raise ValueError("expected --suite-note SUITE=TEXT for a suite")
        notes[suite].append(note.strip())
    if ref_sha is None or base_sha is None or config_name is None:
        ref_sha, base_sha, config_name = preflight_run_args(args)
    lineage = resolve_lineage(
        args.repo, ref_sha, base_sha, args.max_commits, args.since
    )
    first_parents = set(git(
        args.repo, "rev-list", "--first-parent", ref_sha, base_sha,
    ).splitlines())
    if args.run:
        for suite in suites:
            extra[suite].append(("local-run", run_suite(args, suite)))
    payload = {}
    unresolved_pairs = 0
    for suite in suites:
        timeline, skipped = suite_timeline(
            args, suite, lineage, first_parents, extra[suite], config_name
        )
        changes = detect_changepoints(
            timeline, args.ipc_threshold, args.workload_ipc_threshold,
            args.mpki_threshold, args.l1i_threshold, lineage=lineage,
        )
        policy = window_policy(timeline, notes[suite])
        directory = args.out_dir / suite
        pair = resolve_pair(args.repo, timeline, args.diff_pair, changes)
        pair_indices = None
        pair_error = None
        if pair is not None:
            pair_indices = [
                next(i for i, entry in enumerate(timeline) if entry is item)
                for item in pair
            ]
        elif args.diff_pair:
            unresolved_pairs += 1
            pair_error = (
                f"Diff pair not found or ambiguous: "
                f"{args.diff_pair[0]} vs {args.diff_pair[1]}"
            )
            print(f"{suite}: {pair_error}", file=sys.stderr)
        write_tables(
            directory, suite, timeline, changes, skipped, policy,
            pair_error=pair_error,
        )
        images = []
        if args.no_plots:
            clean_stale_charts(directory / "charts")
        else:
            images = write_charts(
                directory / "charts", timeline, changes, pair, policy
            )
        payload[suite] = suite_payload(
            timeline, changes, skipped, images,
            pair_indices=pair_indices, pair_error=pair_error,
        ) | policy
    write_html(args.out_dir / "report.html", payload)
    print(f"Dashboard written to {args.out_dir / 'report.html'}")
    if args.diff_pair and unresolved_pairs == len(suites):
        raise ValueError(
            f"diff pair not found or ambiguous across requested suites: "
            f"{args.diff_pair[0]} vs {args.diff_pair[1]}"
        )


def main(argv=None):
    parser = argument_parser()
    args = parser.parse_args(argv)
    args.repo = args.repo.expanduser().resolve()
    suites = list(dict.fromkeys(
        name.strip() for name in args.suites.split(",") if name.strip()
    ))
    if not suites or any(
        not re.fullmatch(r"[\w-][\w.-]*", name) for name in suites
    ):
        parser.error("expected comma-separated suite names")
    if args.dry_run and not args.run:
        parser.error("--dry-run requires --run")
    try:
        ref_sha, base_sha, config_name = preflight_run_args(args)
        if args.dry_run:
            for suite in suites:
                run_suite(args, suite)
        else:
            build_dashboard(args, suites, ref_sha, base_sha, config_name)
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as e:
        parser.error(str(e))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
