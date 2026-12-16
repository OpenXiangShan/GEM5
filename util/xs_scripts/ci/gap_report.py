"""Report weighted GAP CPI and IPC for the selected checkpoints."""
import json
import math
from pathlib import Path
import re
import sys

from .benchmarks import GAP_MAX_INSTS, GAP_WARMUP


def checkpoint_cpi(root, name):
    stats = root / "spec_all" / name / "m5out/stats.txt"
    phases = stats.read_text().split("Begin Simulation Statistics")[1:]
    if len(phases) != 2:
        raise ValueError(f"{name}: expected warmup and measurement sections")

    def counter(phase, key):
        values = re.findall(
            rf"^{re.escape(key)}[ \t]+(\d+)(?=\s|$)", phase, re.MULTILINE
        )
        if len(values) != 1:
            raise ValueError(f"{name}: missing or invalid {key}")
        return int(values[0])

    warmup, measured = (counter(phase, "simInsts") for phase in phases)
    cycles = counter(phases[1], "system.cpu.numCycles")
    if (
        warmup < GAP_WARMUP
        or measured < 20_000_000
        or abs(warmup + measured - GAP_MAX_INSTS) > 64
        or cycles <= 0
    ):
        raise ValueError(
            f"{name}: invalid replay window "
            f"({warmup=}, {measured=}, {cycles=})"
        )
    return cycles / measured


def report(root):
    weights = json.loads((root / "cluster.json").read_text())
    # The archive retains all weights even when a filter selected fewer points.
    planned = [
        row.split()[0]
        for row in (root / "checkpoints.lst").read_text().splitlines()
        if row.strip()
    ]
    passed = (root / "passed.lst").read_text().splitlines()
    if (
        not planned
        or len(set(planned)) != len(planned)
        or sorted(planned) != sorted(passed)
    ):
        raise ValueError("Missing, duplicate or unexpected GAP checkpoints")

    groups = {}
    for name in planned:
        workload, point = name.rsplit("_", 1)
        weight = float(weights[workload]["points"][point])
        if not math.isfinite(weight) or weight < 0:
            raise ValueError(f"{name}: invalid weight")
        groups.setdefault(workload, []).append(
            (weight, checkpoint_cpi(root, name))
        )

    summary = {}
    print("workload points coverage CPI IPC")
    for workload, pairs in sorted(groups.items()):
        coverage = math.fsum(weight for weight, _ in pairs)
        if coverage <= 0:
            raise ValueError(f"{workload}: no positive checkpoint weight")
        cpi = math.fsum(weight * value for weight, value in pairs) / coverage
        ipc = 1 / cpi
        summary[workload] = dict(
            points=len(pairs),
            coverage=coverage,
            cpi=cpi,
            ipc=ipc,
            roi_insts=int(weights[workload]["insts"]),
        )
        print(
            workload, len(pairs), f"{coverage:.7f}", f"{cpi:.6f}", f"{ipc:.6f}"
        )
    print(f"Checkpoints     : {len(passed)}/{len(planned)}")
    (root / "metrics_summary.json").write_text(
        json.dumps(summary, indent=2, allow_nan=False) + "\n"
    )


if __name__ == "__main__":
    report(Path(sys.argv[1]))
