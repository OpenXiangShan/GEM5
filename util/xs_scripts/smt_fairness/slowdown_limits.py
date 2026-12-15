"""Offline slowdown guarantees for the two SMT modes and their baselines."""

from __future__ import annotations

from collections import defaultdict
from typing import Any


def slowdown(retention: float) -> float | None:
    """Zero progress has unbounded slowdown, not a finite JSON number."""
    return 1.0 / retention if retention else None


def _violates(value: float | None, limit: float) -> bool:
    return value is None or value > limit


def evaluate_limits(
    pair: str,
    threads: list[dict[str, Any]],
    tids_a: tuple[int, int],
    tids_b: tuple[int, int],
    limit: float,
) -> list[dict[str, Any]]:
    rows = []
    for mode, tids in (("A", tids_a), ("B", tids_b)):
        # Manifest order identifies workloads, not hardware thread order.
        (tid0, t0), (tid1, t1) = sorted(zip(tids, threads))
        suffix = mode.lower()
        for baseline, d0, d1 in (
            (f"Solo{mode}", t0[f"d_i_{suffix}"], t1[f"d_i_{suffix}"]),
            ("Full1", slowdown(t0[f"e_i_{suffix}"]), slowdown(t1[f"e_i_{suffix}"])),
        ):
            d_max = None if d0 is None or d1 is None else max(d0, d1)
            worst_tid = None
            if d0 != d1:
                worst_tid = tid0 if d0 == d_max else tid1
            failed = _violates(d_max, limit)
            rows.append({
                "pair": pair,
                "mode": mode,
                "baseline": baseline,
                "tid0": tid0,
                "workload0": t0["workload"],
                "tid1": tid1,
                "workload1": t1["workload"],
                "d0": d0,
                "d1": d1,
                "d_max": d_max,
                "limit": limit,
                "violation_0": int(_violates(d0, limit)),
                "violation_1": int(_violates(d1, limit)),
                "pair_violation": int(failed),
                "margin": limit - d_max if d_max is not None else None,
                "excess": max(0.0, d_max / limit - 1.0) if d_max is not None else None,
                "status": "FAIL" if failed else "PASS",
                "worst_tid": worst_tid,
            })
    return rows


def threshold_sweep(
    rows: list[dict[str, Any]], thresholds: list[float]
) -> list[dict[str, Any]]:
    groups = defaultdict(list)
    for row in rows:
        groups[row["mode"], row["baseline"]].append(row["d_max"])

    sweep = []
    for (mode, baseline), values in groups.items():
        for limit in thresholds:
            violations = sum(_violates(value, limit) for value in values)
            sweep.append({
                "mode": mode,
                "baseline": baseline,
                "limit": limit,
                "valid_pairs": len(values),
                "violated_pairs": violations,
                "violation_rate": violations / len(values),
            })
    return sweep
