"""Save Align scores and weighted counters for SPEC06 0.3c PR comparisons."""

import csv
import hashlib
import json
import math
from pathlib import Path
import sys


SUITES = {"overall_avg": "Overall", "int_avg": "Int", "fp_avg": "FP"}
METRICS = {
    "branch_MPKI": "Branch MPKI",
    "frontendBound": "Frontend",
    "badSpecBound": "Bad spec",
    "backendBound": "Backend",
    "memoryBound": "Memory",
}


def rows(path):
    with path.open(newline="") as stream:
        return list(csv.DictReader(stream))


def summary(archive, scorer):
    results = scorer / "results"
    meta = dict(
        line.split(": ", 1)
        for line in (archive / "metadata.txt").read_text().splitlines()
        if ": " in line
    )
    points = rows(results / "points.csv")
    names = (archive / "passed.lst").read_text().splitlines()
    # Strict CI already checks completed slices. Check what the scorer actually read.
    if sorted(p[""] for p in points) != names or any(
        not math.isclose(float(p["committedInsts"]), 20_000_000, abs_tol=32)
        for p in points
    ):
        raise ValueError("Missing SPEC06 points or wrong instruction count")

    scores = {r[""]: float(r["score"]) for r in rows(results / "score.csv")}
    counters = {}
    for row in rows(results / "weighted.csv"):
        metrics = {}
        for key in METRICS:
            value = float(row.get(key) or "nan")
            upper = 1 if key.endswith("Bound") else math.inf
            if math.isfinite(value) and 0 <= value <= upper:
                metrics[key] = value
        counters[row[""]] = metrics
    benchmarks = {p["bmk"] for p in points}
    if (
        set(counters) != benchmarks
        or set(scores) != benchmarks | SUITES.keys()
    ):
        raise ValueError("Incomplete SPEC06 scores")
    if not all(math.isfinite(v) and v > 0 for v in scores.values()):
        raise ValueError("Invalid SPEC06 score")

    # Compare inputs without publishing runner paths in the artifact.
    keys = (
        "config_path benchmark_type checkpoint_root ref_so extra_args".split()
    )
    digest = hashlib.sha256(json.dumps([meta[k] for k in keys]).encode())
    for name in ("checkpoints.lst", "cluster.json"):
        digest.update((archive / name).read_bytes())
    # Baseline and PR may have used different revisions of the shared scorer.
    for pattern in (
        "batch.py",
        "simpoint_cpt/compute_weighted.py",
        "targets/*.yaml",
        "utils/*.py",
    ):
        for path in sorted(scorer.glob(pattern)):
            digest.update(path.read_bytes())
    return dict(
        commit=meta["commit"],
        inputs=digest.hexdigest(),
        slices=len(points),
        scores=scores,
        counters=counters,
    )


if __name__ == "__main__":
    archive = Path(sys.argv[1])
    try:
        data = summary(archive, Path.cwd())
    except (ValueError, KeyError) as error:
        # The workflow redirects stdout to score.txt.
        print(f"::warning::Skipping SPEC06 summary: {error}", file=sys.stderr)
    else:
        (archive / "metrics_summary.json").write_text(json.dumps(data))
