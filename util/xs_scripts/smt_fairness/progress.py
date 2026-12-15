"""Dual-thread progress from fixed-cycle O3 samples and Solo ROI IPC."""

from __future__ import annotations

import csv
import math
from pathlib import Path
from typing import Any

if __package__:
    from .metrics import FairnessError, percentile
    from .slowdown_limits import slowdown
else:
    from metrics import FairnessError, percentile
    from slowdown_limits import slowdown


SAMPLE_FILE = "system.cpu.smt_progress.csv"
COUNTERS = (
    "committed_t0", "committed_t1", "active_cycles_t0", "active_cycles_t1",
    "both_active_cycles", "no_progress_t0", "no_progress_t1",
)
COLUMNS = {
    "epoch", "window_id", "start_cycle", "end_cycle", "window_cycles",
    "cumulative_t0", "cumulative_t1", "partial_window", *COUNTERS,
}


def progress_settings(value: Any, label: str) -> dict[str, Any] | None:
    if not isinstance(value, dict) or type(value.get("enabled", False)) is not bool:
        raise FairnessError(f"{label} must be an object with a boolean enabled flag")
    if not value.get("enabled"):
        return None
    interval = value.get("interval_cycles", 10000)
    partial = value.get("include_partial_window", False)
    if type(interval) is not int or interval <= 0:
        raise FairnessError(f"{label}.interval_cycles must be a positive integer")
    if type(partial) is not bool:
        raise FairnessError(f"{label}.include_partial_window must be boolean")
    if value.get("baseline", "solo_roi_mean") != "solo_roi_mean":
        raise FairnessError(f"{label}.baseline must be solo_roi_mean")
    return dict(enabled=True, interval_cycles=interval, baseline="solo_roi_mean",
                include_partial_window=partial)


def _last_epoch(path: Path) -> list[dict[str, int]]:
    rows = []
    try:
        with path.open(encoding="utf-8", newline="") as stream:
            reader = csv.DictReader(stream)
            if set(reader.fieldnames or ()) != COLUMNS:
                raise FairnessError(f"invalid progress CSV header in {path}")
            for record in reader:
                try:
                    row = {key: int(value) for key, value in record.items()}
                except (ValueError, TypeError) as exc:
                    raise FairnessError(f"invalid counter at {path}:{reader.line_num}") from exc
                if min(row.values()) < 0 or (rows and row["epoch"] < rows[-1]["epoch"]):
                    raise FairnessError(f"invalid counter or epoch at {path}:{reader.line_num}")
                if rows and row["epoch"] != rows[-1]["epoch"]:
                    rows.clear()
                rows.append(row)
    except (OSError, csv.Error) as exc:
        raise FairnessError(f"cannot read progress samples {path}: {exc}") from exc
    if not rows:
        raise FairnessError(f"no progress samples in {path}")
    return rows


def _merge_windows(
    path: Path, period: int, interval: int, cycles: float, counts: list[float]
) -> list[dict[str, int]]:
    """Validate the final epoch and add raw counters before computing ratios."""
    if period <= 0 or interval % period:
        raise FairnessError(
            f"analysis interval {interval} must be a multiple of positive "
            f"smtProgressInterval={period} for {path}"
        )
    samples = _last_epoch(path)
    windows = []
    totals = [0, 0]
    for index, sample in enumerate(samples):
        size = sample["window_cycles"]
        start = index * period
        a, b, both = (sample[k] for k in (
            "active_cycles_t0", "active_cycles_t1", "both_active_cycles"
        ))
        if (
            sample["window_id"] != index or sample["start_cycle"] != start
            or sample["end_cycle"] != start + size or not 0 < size <= period
            or sample["partial_window"] != int(size < period)
            or (size < period and index != len(samples) - 1)
            or both > min(a, b) or a + b - both > size
            or sample["no_progress_t0"] > a or sample["no_progress_t1"] > b
        ):
            raise FairnessError(f"invalid progress window {index} in {path}")
        for tid in (0, 1):
            totals[tid] += sample[f"committed_t{tid}"]
            if totals[tid] != sample[f"cumulative_t{tid}"]:
                raise FairnessError(f"inconsistent cumulative T{tid} in {path} window {index}")
        if start % interval == 0:
            windows.append(dict.fromkeys(COUNTERS, 0))
            windows[-1].update(epoch=sample["epoch"], window_id=start // interval,
                               start_cycle=start)
        window = windows[-1]
        for field in COUNTERS:
            window[field] += sample[field]
        length = sample["end_cycle"] - window["start_cycle"]
        window.update(end_cycle=sample["end_cycle"], window_cycles=length,
                      cumulative_t0=totals[0], cumulative_t1=totals[1],
                      partial_window=int(length < interval))
    if windows[-1]["end_cycle"] != cycles or totals != counts:
        raise FairnessError(f"progress totals disagree with final numCycles or commits in {path}")
    return windows


def _fairness(values: list[float]) -> float | None:
    return min(values) / max(values) if max(values) else None


def _finite_percentile(values: list[float], quantile: float) -> float | None:
    # Unbounded slowdowns participate in ranking but cannot be JSON numbers.
    value = percentile(values, quantile) if values else None
    return value if value is not None and math.isfinite(value) else None


def evaluate_progress(
    *, pair: str, mode: str, stats: Path, tids: tuple[int, int],
    threads: list[dict[str, Any]], period: int, cycles: float,
    counts: list[float], settings: dict[str, Any], limit: float | None,
) -> tuple[dict[str, Any], list[dict[str, Any]]]:
    if set(tids) != {0, 1}:
        raise FairnessError(f"Pair{mode}: progress requires hardware TIDs 0 and 1")
    by_tid = [threads[tids.index(tid)] for tid in (0, 1)]
    solo = [thread[f"solo_{mode.lower()}_ipc"] for thread in by_tid]
    if not all(math.isfinite(ipc) and ipc > 0 for ipc in solo):
        raise FairnessError(f"Pair{mode}: progress requires positive Solo IPC")
    interval = settings["interval_cycles"]
    windows = _merge_windows(stats.with_name(SAMPLE_FILE), period, interval, cycles, counts)
    labels = dict(pair=pair, mode=mode, baseline=f"Solo{mode}",
                  workload0=by_tid[0]["workload"], workload1=by_tid[1]["workload"])
    rows = []
    fairness = []
    slowdowns = []
    valid_cycles = violation_cycles = longest = streak = 0
    zero = stalled = 0
    for w in windows:
        length = w["window_cycles"]
        included = w["both_active_cycles"] == length and (
            not w["partial_window"] or settings["include_partial_window"]
        )
        ipc = [w[f"committed_t{i}"] / length for i in (0, 1)]
        s = [ipc[i] / solo[i] for i in (0, 1)]
        p = [w[f"cumulative_t{i}"] / solo[i] for i in (0, 1)]
        gap = abs(p[0] - p[1])
        f = _fairness(s)
        dmax = slowdown(min(s))
        violation = None
        if included:
            valid_cycles += length
            if f is not None:
                fairness.append(f)
            zero += min(s) == 0
            stalled += max(s) == 0
            slowdowns.append(dmax if dmax is not None else math.inf)
            if limit is not None:
                violation = dmax is None or dmax > limit
        if violation:
            violation_cycles += length
            streak += length
            longest = max(longest, streak)
        else:
            streak = 0
        rows.append({
            **labels, **w, "included": included, "ipc_t0": ipc[0], "ipc_t1": ipc[1],
            "s_t0": s[0], "s_t1": s[1], "d_t0": slowdown(s[0]), "d_t1": slowdown(s[1]),
            "f_window": f, "u": slowdown(f) if f else None, "d_max": dmax,
            "p_t0": p[0], "p_t1": p[1], "f_progress": _fairness(p),
            "progress_gap": gap, "gap_norm": gap / w["end_cycle"],
            "limit": limit, "violation": violation,
        })

    timed = limit is not None and valid_cycles > 0
    summary = {
        **labels, "epoch": rows[-1]["epoch"], "sample_cycles": period,
        "interval_cycles": interval, "limit": limit, "total_windows": len(rows),
        "valid_windows": len(slowdowns), "valid_cycles": valid_cycles,
        "window_f_mean": sum(fairness) / len(fairness) if fairness else None,
        "window_f_p05": percentile(fairness, 0.05) if fairness else None,
        "window_f_min": min(fairness, default=None),
        "window_dmax_p95": _finite_percentile(slowdowns, 0.95),
        "window_dmax_p99": _finite_percentile(slowdowns, 0.99),
        "progress_f_final": rows[-1]["f_progress"],
        "max_progress_gap": max(r["progress_gap"] for r in rows),
        "time_violation_rate": violation_cycles / valid_cycles if timed else None,
        "max_violation_cycles": longest if timed else None,
        "zero_progress_windows": zero, "both_stalled_windows": stalled,
    }
    return summary, rows
