"""Summarize post-warmup trace IPC and branch MPKI."""

import argparse
import math
from pathlib import Path
import sys

from .benchmarks import BenchmarkProfile, resolve_benchmark
from .trace_metrics import (
    _effective_window,
    export_archive_summary,
    load_archive_window_context,
    read_cpu_config,
    read_weights,
    valid_trace_name,
    verify_trace_stats_file,
    write_json_atomic,
)


def summarize_trace_results(
    config: BenchmarkProfile, stats_root: str | Path, names
) -> int:
    """Print measurement IPC/MPKI using only archived run outputs."""
    root = Path(stats_root)
    archive_dir = root.parent
    print(f"{config.benchmark_type}: measurement after warmup")
    print(f"{'Trace':<32} {'Status':<8} {'IPC':>12} {'Branch MPKI':>12}")
    try:
        (
            windows_by_trace,
            samples,
            ov_warmup,
            ov_maxinsts,
            ov_maxinsts_set,
        ) = load_archive_window_context(archive_dir)
    except (OSError, ValueError) as error:
        print(f"Archive context failed: {error}")
        print("Overall averages unavailable: failed or incomplete runs")
        print("Failed traces: 1")
        return 1
    weights_path = None
    if config.weights:
        archived = archive_dir / "cluster.json"
        weights_path = archived if archived.is_file() else config.weights
    failed = 0
    results = {}
    if not names:
        print("No trace workloads to score")
        return 1
    for name in sorted(names):
        directory = root / name
        try:
            if not valid_trace_name(name):
                raise ValueError("invalid trace name")
            stats_file = directory / "stats.txt"
            width, cfg_warmup, cfg_maxinsts = read_cpu_config(
                stats_file, archive_dir
            )
            exp_warmup, exp_sample = _effective_window(
                name,
                windows_by_trace,
                samples,
                cfg_warmup,
                cfg_maxinsts,
                ov_warmup,
                ov_maxinsts,
                ov_maxinsts_set,
            )
            row = verify_trace_stats_file(
                stats_file,
                issue_width=width,
                exp_warmup=exp_warmup,
                exp_sample=exp_sample,
            )
            ipc = row.get("ipc")
            mpki = row.get("commit_branch_mpki")
            if (
                ipc is None
                or mpki is None
                or not math.isfinite(ipc)
                or not math.isfinite(mpki)
                or ipc <= 0
                or mpki < 0
            ):
                raise ValueError("invalid measurement statistics")
            results[name] = (ipc, mpki)
            print(f"{name:<32} {'passed':<8} {ipc:>12.6f} {mpki:>12.6f}")
        except (OSError, ValueError, KeyError, IndexError) as error:
            failed += 1
            print(f"{name:<32} failed: {error}")
    if not failed and results:
        try:
            groups = [dict.fromkeys(results, 1.0)]
            if weights_path:
                workloads = read_weights(Path(weights_path).read_bytes())
                groups = [
                    {
                        name: weight
                        for name, weight in points.items()
                        if name in results
                    }
                    for points in workloads.values()
                ]
                groups = [points for points in groups if points]
            weights = {}
            for points in groups:
                group_total = sum(points.values())
                if (
                    not math.isfinite(group_total)
                    or group_total <= 0
                    or any(
                        not math.isfinite(w) or w <= 0 for w in points.values()
                    )
                ):
                    raise ValueError("invalid trace weights")
                # Normalize selected slices, then weight workloads equally.
                total = group_total * len(groups)
                weights.update(
                    {
                        name: (
                            w / total
                            if math.isfinite(total)
                            else (w / group_total) / len(groups)
                        )
                        for name, w in points.items()
                    }
                )
            if results.keys() - weights.keys():
                missing = sorted(results.keys() - weights.keys())
                raise ValueError(f"traces missing weights: {missing}")
            ipc = sum(weights[name] * row[0] for name, row in results.items())
            mpki = sum(weights[name] * row[1] for name, row in results.items())
            label = (
                "equal workload weights"
                if weights_path
                else "equal trace weights"
            )
            print(f"Overall IPC ({label}): {ipc:.6f}")
            print(f"Overall branch MPKI ({label}): {mpki:.6f}")
        except (OSError, ValueError, KeyError, TypeError) as error:
            failed += 1
            print(f"Aggregation failed: {error}")
    else:
        print("Overall averages unavailable: failed or incomplete runs")
    print(f"Failed traces: {failed}")
    return int(failed > 0)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("benchmark_type")
    parser.add_argument("archive", type=Path)
    parser.add_argument(
        "--summary-json", type=Path, help="Write structured ROI metrics here"
    )
    args = parser.parse_args()
    names = (args.archive / "passed.lst").read_text().splitlines()
    status = summarize_trace_results(
        resolve_benchmark(args.benchmark_type),
        args.archive / "spec_all",
        names,
    )
    if args.summary_json:
        try:
            summary = export_archive_summary(args.archive, args.benchmark_type)
            if status == 0:
                scored = set(
                    summary["slices"]
                    if summary["aggregation_mode"] == "weighted"
                    else summary["workloads"]
                )
                expected_passed = {
                    line.strip() for line in names if line.strip()
                }
                ci_score = summary.get("ci_score")
                if (
                    scored != expected_passed
                    or not isinstance(ci_score, dict)
                    or ci_score.get("ipc") is None
                    or ci_score.get("branch_mpki") is None
                ):
                    raise ValueError(
                        "summary scored trace set disagrees with passed.lst"
                    )
            write_json_atomic(args.summary_json, summary)
        except (
            OSError,
            ValueError,
            KeyError,
            TypeError,
            OverflowError,
        ) as error:
            print(
                f"Failed to write summary JSON to {args.summary_json}: "
                f"{error}",
                file=sys.stderr,
            )
            status = 1
    raise SystemExit(status)
