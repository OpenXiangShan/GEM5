"""Extract and compare gem5 performance metrics."""

import argparse
import csv
import hashlib
import json
import math
import re
import shlex
from pathlib import Path


STAT_LINE = re.compile(
    r"^(\S+)\s+([-+]?(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][-+]?\d+)?)"
    r"\s*(?:#\s*(.*))?$"
)


def read_stats(path):
    """Read the last complete statistics block as finite numeric metrics."""
    text = Path(path).read_text()
    blocks = text.split("Begin Simulation Statistics")
    if len(blocks) < 2 or "End Simulation Statistics" not in blocks[-1]:
        raise ValueError(f"No complete statistics block in {path}")
    block = blocks[-1].split("End Simulation Statistics", 1)[0]
    metrics = {}
    for line in block.splitlines():
        match = STAT_LINE.match(line)
        if not match:
            continue
        value = float(match.group(2))
        if math.isfinite(value):
            metrics[match.group(1)] = {
                "value": value,
                "description": match.group(3) or "",
            }
    return metrics


def workload_ipc(metrics):
    """SMT exposes per-thread ipc entries and a single aggregate totalIpc."""
    ipc = metrics.get("system.cpu.ipc", metrics.get("system.cpu.totalIpc", {}))
    return ipc.get("value")


def normalized_metrics(metrics):
    """Add per-million-instruction values for count metrics."""
    committed = metrics.get(
        "system.cpu.committedInsts", metrics.get("system.cpu.committedInsts::total", {})
    )
    insts = committed.get("value")
    normalized = {}
    if not insts or insts <= 0:
        return normalized
    for name, item in metrics.items():
        if "(Count)" in item["description"]:
            normalized[name + ".per_minst"] = {
                "value": item["value"] * 1_000_000 / insts,
                "description": "count per million committed instructions",
            }
    return normalized


def comparable_metrics(metrics):
    """Use rates as-is and normalize count metrics by committed instructions."""
    result = {
        name: item
        for name, item in metrics.items()
        if "(Count)" not in item["description"]
    }
    result.update(normalized_metrics(metrics))
    return result


def metric_changes(before, after):
    """Yield the name, values and relative change for each comparable metric."""
    for name in before.keys() & after.keys():
        old = before[name]["value"]
        new = after[name]["value"]
        if old == 0 or not math.isfinite(old) or not math.isfinite(new):
            continue
        delta = new / old - 1
        if math.isfinite(delta):
            yield name, old, new, delta


def read_legacy_scores(path):
    """Read the final SPEC table and per-GHz averages from a legacy score.txt."""
    parts = re.split(r"^=+ (SPEC\d+) =+$", path.read_text(), flags=re.M)
    if len(parts) < 3:
        raise ValueError("Missing SPEC report")
    suite, report = parts[-2:]
    scores = {}
    averages = {}
    for line in report.splitlines():
        fields = line.split()
        # Benchmark rows contain name, time, ref_time, score and coverage.
        if len(fields) == 5 and re.fullmatch(r"[\w.-]+", fields[0]):
            value = float(fields[3])
            if math.isfinite(value) and value > 0:
                scores[fields[0]] = value
        elif match := re.fullmatch(r"Estimated (\w+) score per GHz:\s+(\S+)", line):
            averages[match[1].lower() + "_avg"] = float(match[2])
    return suite, scores, averages


def score_summary(score_script, names):
    """Read aggregate scores from the same pass that writes score.txt."""
    (score_file,) = Path("results").glob("*-score.csv")
    points_file = score_file.with_name(
        score_file.name.removesuffix("-score.csv") + ".csv"
    )
    with points_file.open(newline="") as stream:
        if sorted(row[""] for row in csv.DictReader(stream)) != sorted(names):
            raise ValueError("Scored checkpoints do not match passed.lst")
    with score_file.open(newline="") as stream:
        scores = {row[""]: float(row["score"]) for row in csv.DictReader(stream)}
    if not scores or any(not math.isfinite(v) or v <= 0 for v in scores.values()):
        raise ValueError("Invalid aggregate scores")

    digest = hashlib.sha256()
    for pattern in (score_script, "batch.py", "simpoint_cpt/compute_weighted.py",
                    "targets/*.yaml", "utils/*.py"):
        for path in sorted(Path().glob(pattern)):
            digest.update(path.read_bytes())
    return {"scores": scores, "score_inputs": digest.hexdigest()}


def comparison_args(extra_args):
    """Compare DRAMSim3 settings independently of the runner checkout path."""
    if "--dramsim3-ini=" not in extra_args:
        return extra_args
    args = shlex.split(extra_args)
    for index, arg in enumerate(args):
        if arg.startswith("--dramsim3-ini="):
            ini = Path(arg.split("=", 1)[1])
            digest = hashlib.sha256(ini.read_bytes()).hexdigest()
            args[index] = f"--dramsim3-ini=sha256:{digest}"
    return shlex.join(args)


def archive_summary(archive, stats_path, score_script=None):
    """Export checkpoint metrics and any scores supplied by the scorer."""
    metadata = dict(
        line.split(": ", 1)
        for line in (archive / "metadata.txt").read_text().splitlines()
        if ": " in line
    )
    metadata["extra_args"] = comparison_args(metadata["extra_args"])
    keys = ("benchmark_type", "config_path", "checkpoint_root", "ref_so", "extra_args")
    digest = hashlib.sha256(json.dumps([metadata[key] for key in keys]).encode())
    digest.update((archive / "checkpoints.lst").read_bytes())
    if (archive / "cluster.json").is_file():
        digest.update((archive / "cluster.json").read_bytes())
    names = (archive / "passed.lst").read_text().splitlines()
    summary = {
        "commit": metadata["commit"],
        "inputs": digest.hexdigest(),
        "workloads": {
            name: read_stats(archive / "spec_all" / name / stats_path)
            for name in names
        },
    }
    if score_script:
        try:
            summary.update(score_summary(score_script, names))
        except (OSError, ValueError, KeyError) as error:
            print(f"::warning::Aggregate scores unavailable: {error}")
    return summary


def compare_summaries(baseline, candidate):
    """Return paired workloads after checking profile and coverage compatibility."""
    if baseline["inputs"] != candidate["inputs"]:
        raise ValueError("Different configurations, checkpoints, weights, or REF")
    before = baseline["workloads"]
    after = candidate["workloads"]
    if not before or before.keys() != after.keys():
        raise ValueError("Incompatible workload coverage")
    return [(name, before[name], after[name]) for name in sorted(before)]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("stats_path")
    parser.add_argument("--score-script")
    args = parser.parse_args()
    summary = archive_summary(args.archive, args.stats_path, args.score_script)
    (args.archive / "checkpoint_metrics.json").write_text(
        json.dumps(summary, separators=(",", ":"))
    )
