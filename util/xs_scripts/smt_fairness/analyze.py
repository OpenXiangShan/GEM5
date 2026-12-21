#!/usr/bin/env python3
"""Report SMT fairness, efficiency, causal statistics, slowdown and progress."""

from __future__ import annotations

import argparse
import csv
import hashlib
import json
import math
import random
import re
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Iterable

if __package__:
    from .metrics import FairnessError, percentile as _percentile
    from .progress import evaluate_progress, progress_settings
    from .slowdown_limits import evaluate_limits, slowdown, threshold_sweep
else:
    from metrics import FairnessError, percentile as _percentile
    from progress import evaluate_progress, progress_settings
    from slowdown_limits import evaluate_limits, slowdown, threshold_sweep


COMMITTED_STATS = (
    "system.cpu.commit.instsCommitted",
    "system.cpu.committedInsts",
)
CYCLE_STATS = (
    "system.cpu.numCycles",
    "system.cpu.baseStats.numCycles",
)
IPC_STATS = (
    "system.cpu.ipc",
)


@dataclass(frozen=True)
class ScenarioRef:
    stats: Path
    tid: int
    config: Path | None = None


@dataclass(frozen=True)
class ThreadInput:
    id: int
    name: str
    full1: ScenarioRef
    solo_a: ScenarioRef
    solo_b: ScenarioRef


@dataclass(frozen=True)
class PairInput:
    stats: Path
    tids: tuple[int, int]
    config: Path | None = None


@dataclass(frozen=True)
class Manifest:
    pair: str
    threads: tuple[ThreadInput, ThreadInput]
    pair_a: PairInput
    pair_b: PairInput
    measurement: dict[str, Any] | None = None
    fairness: dict[str, Any] | None = None


@dataclass(frozen=True)
class ThreadMeasurement:
    workload: str
    tid: int
    committed_insts: float | None
    cycles: float | None
    ipc: float
    ipc_source: str
    sibling_commits: float | None = None


def _parse_number(value: str, *, where: str) -> float:
    try:
        result = float(value)
    except ValueError as exc:
        raise FairnessError(f"invalid statistic value at {where}: {value!r}") from exc
    if not math.isfinite(result):
        raise FairnessError(f"non-finite statistic value at {where}: {value!r}")
    return result


def read_stats(path: Path, *, last_block: bool = False) -> dict[str, float]:
    if not path.is_file():
        raise FairnessError(f"stats file does not exist: {path}")
    values: dict[str, float] = {}
    for line_number, raw_line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        line = raw_line.strip()
        if last_block and line.startswith("---") and "Begin Simulation Statistics" in line:
            values.clear()
        if not line or line.startswith("#") or line.startswith("---"):
            continue
        fields = line.split(maxsplit=2)
        if len(fields) < 2:
            continue
        name, value = fields[0], fields[1]
        if not re.match(r"^[-+]?(?:nan|inf|(?:\d|\.))", value, re.IGNORECASE):
            continue
        try:
            values[name] = _parse_number(value, where=f"{path}:{line_number}")
        except FairnessError:
            # gem5 stats descriptions occasionally include non-numeric columns.
            continue
    if not values:
        raise FairnessError(f"no statistics parsed from {path}")
    return values


def _lookup_vector(
    stats: dict[str, float],
    bases: Iterable[str],
    tid: int,
    *,
    scalar_any_tid: bool = False,
) -> tuple[float, str] | None:
    if tid < 0:
        raise FairnessError(f"thread index must be non-negative, got {tid}")
    for base in bases:
        vector_name = f"{base}::{tid}"
        if vector_name in stats:
            return stats[vector_name], vector_name
    if tid == 0 or scalar_any_tid:
        for base in bases:
            if base in stats:
                return stats[base], base
    return None


def measure(
    stats_path: Path, tid: int, workload: str, *, progress: bool = False,
    stats: dict[str, float] | None = None,
) -> ThreadMeasurement:
    if stats is None:
        stats = read_stats(stats_path, last_block=progress)
    sources = COMMITTED_STATS[:1] if progress else COMMITTED_STATS
    committed = _lookup_vector(stats, sources, tid)
    # CPU cycles are a core-wide measurement, not a separate per-thread
    # counter. The scalar cycle statistic therefore applies to every tid.
    if progress:
        cycles = next(((stats[k], k) for k in CYCLE_STATS if k in stats), None)
    else:
        cycles = _lookup_vector(stats, CYCLE_STATS, tid, scalar_any_tid=True)

    if committed and cycles and cycles[0] > 0:
        ipc = committed[0] / cycles[0]
        return ThreadMeasurement(
            workload=workload,
            tid=tid,
            committed_insts=committed[0],
            cycles=cycles[0],
            ipc=ipc,
            ipc_source=f"{committed[1]}/{cycles[1]}",
            sibling_commits=stats.get(f"{COMMITTED_STATS[0]}::{1 - tid}"),
        )

    if progress:
        raise FairnessError(
            f"progress requires commit.instsCommitted and positive numCycles "
            f"for tid {tid} in the final stats block of {stats_path}"
        )
    reported_ipc = _lookup_vector(stats, IPC_STATS, tid)
    if reported_ipc:
        return ThreadMeasurement(
            workload=workload,
            tid=tid,
            committed_insts=committed[0] if committed else None,
            cycles=cycles[0] if cycles else None,
            ipc=reported_ipc[0],
            ipc_source=reported_ipc[1],
        )

    expected = ", ".join(f"{name}::{tid}" for name in (*COMMITTED_STATS, *IPC_STATS))
    raise FairnessError(
        f"cannot determine IPC for tid {tid} in {stats_path}; expected one of: {expected}"
    )


def _scenario_ref(value: Any, field: str, base_dir: Path) -> ScenarioRef:
    if not isinstance(value, dict):
        raise FairnessError(f"{field} must be an object with stats and tid")
    stats = value.get("stats")
    tid = value.get("tid", 0)
    if not isinstance(stats, str) or not stats:
        raise FairnessError(f"{field}.stats must be a non-empty path")
    if not isinstance(tid, int) or isinstance(tid, bool) or tid < 0:
        raise FairnessError(f"{field}.tid must be a non-negative integer")
    path = Path(stats).expanduser()
    if not path.is_absolute():
        path = base_dir / path
    path = path.resolve()
    config = value.get("config")
    if config is None:
        config_path = path.parent / "config.ini"
    elif not isinstance(config, str) or not config:
        raise FairnessError(f"{field}.config must be a non-empty path")
    else:
        config_path = Path(config).expanduser()
        if not config_path.is_absolute():
            config_path = base_dir / config_path
    return ScenarioRef(path, tid, config_path.resolve())


def _pair_input(value: Any, field: str, base_dir: Path) -> PairInput:
    if not isinstance(value, dict):
        raise FairnessError(f"{field} must be an object with stats and tids")
    stats = value.get("stats")
    tids = value.get("tids")
    if not isinstance(stats, str) or not stats:
        raise FairnessError(f"{field}.stats must be a non-empty path")
    if (
        not isinstance(tids, list)
        or len(tids) != 2
        or any(not isinstance(tid, int) or isinstance(tid, bool) or tid < 0 for tid in tids)
    ):
        raise FairnessError(f"{field}.tids must contain two non-negative integers")
    if tids[0] == tids[1]:
        raise FairnessError(f"{field}.tids must identify two distinct threads")
    path = Path(stats).expanduser()
    if not path.is_absolute():
        path = base_dir / path
    path = path.resolve()
    config = value.get("config")
    if config is None:
        config_path = path.parent / "config.ini"
    elif not isinstance(config, str) or not config:
        raise FairnessError(f"{field}.config must be a non-empty path")
    else:
        config_path = Path(config).expanduser()
        if not config_path.is_absolute():
            config_path = base_dir / config_path
    return PairInput(path, (tids[0], tids[1]), config_path.resolve())


def _fairness_settings(value: Any, label: str) -> dict[str, Any] | None:
    if not isinstance(value, dict):
        raise FairnessError(f"{label} must be an object")
    settings = {}
    progress = progress_settings(value.get("progress", {}), f"{label}.progress")
    if progress:
        settings["progress"] = progress
    if "slowdown_limit" not in value and "slowdown_thresholds" not in value:
        return settings or None

    def positive_number(number: Any, field: str) -> float:
        if (
            type(number) not in (int, float)
            or number <= 0
            or not math.isfinite(number)
        ):
            raise FairnessError(f"{label}.{field} must be a positive finite number")
        return float(number)

    limit = positive_number(value.get("slowdown_limit"), "slowdown_limit")
    thresholds = value.get("slowdown_thresholds", [])
    if not isinstance(thresholds, list):
        raise FairnessError(f"{label}.slowdown_thresholds must be a list")
    levels = {limit}
    for index, threshold in enumerate(thresholds):
        levels.add(positive_number(threshold, f"slowdown_thresholds[{index}]"))
    return {"slowdown_limit": limit, "slowdown_thresholds": sorted(levels), **settings}


def _manifest_from_payload(
    payload: Any,
    base_dir: Path,
    label: str,
    default_fairness: dict[str, Any] | None = None,
) -> Manifest:
    if not isinstance(payload, dict):
        raise FairnessError(f"{label} must be an object")
    pair = payload.get("pair")
    if not isinstance(pair, str) or not pair:
        raise FairnessError(f"{label}.pair must be a non-empty string")
    raw_threads = payload.get("threads")
    if not isinstance(raw_threads, list) or len(raw_threads) != 2:
        raise FairnessError(f"{label}.threads must contain exactly two entries")

    threads: list[ThreadInput] = []
    for index, raw in enumerate(raw_threads):
        if not isinstance(raw, dict):
            raise FairnessError(f"{label}.threads[{index}] must be an object")
        thread_id = raw.get("id", index)
        name = raw.get("name")
        if not isinstance(thread_id, int) or isinstance(thread_id, bool) or thread_id < 0:
            raise FairnessError(
                f"{label}.threads[{index}].id must be a non-negative integer"
            )
        if not isinstance(name, str) or not name:
            raise FairnessError(
                f"{label}.threads[{index}].name must be a non-empty string"
            )
        threads.append(
            ThreadInput(
                id=thread_id,
                name=name,
                full1=_scenario_ref(
                    raw.get("full1"),
                    f"{label}.threads[{index}].full1",
                    base_dir,
                ),
                solo_a=_scenario_ref(
                    raw.get("solo_a"),
                    f"{label}.threads[{index}].solo_a",
                    base_dir,
                ),
                solo_b=_scenario_ref(
                    raw.get("solo_b"),
                    f"{label}.threads[{index}].solo_b",
                    base_dir,
                ),
            )
        )
    if threads[0].id == threads[1].id:
        raise FairnessError("thread ids must be distinct")
    measurement = payload.get("measurement")
    if measurement is not None:
        if not isinstance(measurement, dict):
            raise FairnessError(f"{label}.measurement must be an object")
        mode = measurement.get("mode")
        if mode not in (None, "fixed_work", "fixed_cycle", "first_thread_limit"):
            raise FairnessError(
                f"{label}.measurement.mode must be fixed_work, fixed_cycle or first_thread_limit"
            )
        target_insts = measurement.get("target_insts")
        if target_insts is not None and (
            not isinstance(target_insts, int)
            or isinstance(target_insts, bool)
            or target_insts <= 0
        ):
            raise FairnessError(
                f"{label}.measurement.target_insts must be a positive integer"
            )
    fairness = _fairness_settings(payload.get("fairness", {}), f"{label}.fairness")
    if default_fairness and fairness and fairness != default_fairness:
        raise FairnessError(f"{label}.fairness conflicts with manifest.fairness")
    return Manifest(
        pair=pair,
        threads=(threads[0], threads[1]),
        pair_a=_pair_input(payload.get("pair_a"), f"{label}.pair_a", base_dir),
        pair_b=_pair_input(payload.get("pair_b"), f"{label}.pair_b", base_dir),
        measurement=measurement,
        fairness=fairness or default_fairness,
    )


def load_manifests(path: Path) -> list[Manifest]:
    try:
        payload = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise FairnessError(f"cannot read manifest {path}: {exc}") from exc
    if not isinstance(payload, dict):
        raise FairnessError("manifest root must be an object")
    base_dir = path.parent.resolve()
    if "pairs" not in payload:
        return [_manifest_from_payload(payload, base_dir, "manifest")]
    raw_pairs = payload["pairs"]
    if not isinstance(raw_pairs, list) or not raw_pairs:
        raise FairnessError("manifest.pairs must be a non-empty list")
    fairness = _fairness_settings(payload.get("fairness", {}), "manifest.fairness")
    return [
        _manifest_from_payload(item, base_dir, f"pairs[{index}]", fairness)
        for index, item in enumerate(raw_pairs)
    ]


def load_manifest(path: Path) -> Manifest:
    manifests = load_manifests(path)
    if len(manifests) != 1:
        raise FairnessError("load_manifest expects exactly one pair")
    return manifests[0]


def _ratio(numerator: float, denominator: float, label: str) -> float:
    if denominator <= 0:
        raise FairnessError(f"{label}: denominator must be positive, got {denominator}")
    if numerator < 0:
        raise FairnessError(f"{label}: numerator must be non-negative, got {numerator}")
    return numerator / denominator


CONFIG_COMMON_KEYS = (
    "numROBEntries",
    "LQEntries",
    "SQEntries",
    "RARQEntries",
    "RAWQEntries",
    "SbufferEntries",
    "decodeWidth",
    "renameWidth",
    "commitWidth",
    "fetchWidth",
    "numPhysIntRegs",
    "numPhysFloatRegs",
    "numPhysVecRegs",
    "numPhysVecPredRegs",
    "smtFTQMode",
    "smtFTQPolicy",
)

CONFIG_EXPECTED_MODES = {
    "Dynamic": {
        "enableSpMT": "false",
        "smtROBPolicy": "DynamicBorrowing",
        "smtLSQMode": "Shared",
        "smtLSQPolicy": "DynamicBorrowing",
    },
    "SpMT": {
        "enableSpMT": "true",
        "smtROBPolicy": "Partitioned",
        "smtLSQMode": "Independent",
        "smtLSQPolicy": "Partitioned",
        "smtPregPolicy": "Partitioned",
    },
}


def _read_config(path: Path) -> tuple[dict[str, str], str]:
    if not path.is_file():
        raise FairnessError(f"config file does not exist: {path}")
    values: dict[str, str] = {}
    for raw_line in path.read_text(encoding="utf-8").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#") or line.startswith("[") or "=" not in line:
            continue
        key, value = line.split("=", 1)
        values[key.strip()] = value.strip()
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    return values, digest


def audit_pair_configs(manifest: Manifest) -> dict[str, Any]:
    configs: list[tuple[str, Path, str]] = [
        ("PairA", manifest.pair_a.config, "Dynamic"),
        ("PairB", manifest.pair_b.config, "SpMT"),
    ]
    for thread_index, thread in enumerate(manifest.threads):
        configs.append(
            (f"SoloA.thread{thread_index}", thread.solo_a.config, "Dynamic")
        )
        configs.append(
            (f"SoloB.thread{thread_index}", thread.solo_b.config, "SpMT")
        )

    parsed: list[tuple[str, Path, str, dict[str, str], str]] = []
    for scenario, path, mode in configs:
        if path is None:
            raise FairnessError(f"{scenario}: config path is missing")
        values, digest = _read_config(path)
        for key, expected in CONFIG_EXPECTED_MODES[mode].items():
            actual = values.get(key)
            if actual != expected:
                raise FairnessError(
                    f"{scenario}: {key}={actual!r}, expected {expected!r} "
                    f"for {mode} mode ({path})"
                )
        parsed.append((scenario, path, mode, values, digest))

    reference = parsed[0][3]
    for key in CONFIG_COMMON_KEYS:
        expected = reference.get(key)
        if expected is None:
            raise FairnessError(f"PairA config is missing common field {key}")
        for scenario, path, _, values, _ in parsed[1:]:
            actual = values.get(key)
            if actual != expected:
                raise FairnessError(
                    f"configuration mismatch for {key}: PairA={expected!r}, "
                    f"{scenario}={actual!r} ({path})"
                )

    return {
        "status": "pass",
        "configs": [
            {
                "scenario": scenario,
                "mode": mode,
                "path": str(path),
                "sha256": digest,
            }
            for scenario, path, mode, _, digest in parsed
        ],
        "common_fields": {key: reference[key] for key in CONFIG_COMMON_KEYS},
    }


def _pair_metrics(values: Iterable[float], name: str) -> dict[str, float | None]:
    items = tuple(values)
    if len(items) != 2:
        raise FairnessError(f"{name}: expected two per-thread values")
    d_max = slowdown(min(items))
    d_min = slowdown(max(items))
    return {
        f"stp_{name}": sum(items),
        f"f_min_{name}": min(items),
        f"d_max_{name}": d_max,
        f"u_{name}": d_max / d_min if d_max is not None and d_min is not None else None,
    }


def _thread_stat(
    stats: dict[str, float], bases: Iterable[str], tid: int
) -> float | None:
    for base in bases:
        for name in (f"{base}::{tid}", f"{base}::thread{tid}"):
            if name in stats:
                return stats[name]
    if tid == 0:
        for base in bases:
            if base in stats:
                return stats[base]
    return None


def _share(value: float | None, total: float | None) -> float | None:
    if value is None or total is None or total <= 0:
        return None
    return value / total


def _causal_thread_row(
    stats: dict[str, float],
    *,
    pair: str,
    scenario: str,
    tid: int,
    workload: str,
    total_renamed: float,
    total_dispatched: float,
    total_committed: float,
    total_iq: float,
) -> dict[str, Any]:
    renamed = _thread_stat(stats, ("system.cpu.rename.renamedInsts",), tid)
    dispatched = _thread_stat(stats, ("system.cpu.iew.dispatchedInsts",), tid)
    committed = _thread_stat(stats, COMMITTED_STATS, tid)
    iq_insts = sum(
        value
        for name, value in stats.items()
        if name.startswith("system.cpu.scheduler.")
        and ".instsNum::" in name
        and name.endswith(f"::{tid}")
    )

    stall_events: dict[str, float] = {}
    for prefix, source in (
        ("system.cpu.rename.smtStallEvents_", "rename"),
        ("system.cpu.iew.smtStallEvents_", "iew"),
    ):
        suffix = f"::{tid}"
        for name, value in stats.items():
            if not name.startswith(prefix) or not name.endswith(suffix):
                continue
            reason = name[len(prefix):-len(suffix)]
            stall_events[f"{source}.{reason}"] = value

    dominant_source = ""
    dominant_reason = ""
    dominant_events = 0.0
    if stall_events:
        dominant_key, dominant_events = max(stall_events.items(), key=lambda item: item[1])
        dominant_source, dominant_reason = dominant_key.split(".", 1)

    return {
        "pair": pair,
        "scenario": scenario,
        "thread_id": tid,
        "workload": workload,
        "renamed_insts": renamed,
        "dispatch_insts": dispatched,
        "commit_insts": committed,
        "iq_insts": iq_insts,
        "rename_share": _share(renamed, total_renamed),
        "dispatch_share": _share(dispatched, total_dispatched),
        "commit_share": _share(committed, total_committed),
        "iq_share": _share(iq_insts, total_iq),
        "rob_full_cycles": _thread_stat(
            stats, ("system.cpu.commit.ROBFull",), tid
        ),
        "lq_full_cycles": _thread_stat(
            stats, ("system.cpu.lsq.lqFullCycles",), tid
        ),
        "sq_full_cycles": _thread_stat(
            stats, ("system.cpu.lsq.sqFullCycles",), tid
        ),
        "lsq_full_cycles": _thread_stat(
            stats, ("system.cpu.lsq.lsqFullCycles",), tid
        ),
        "sbuffer_full_cycles": _thread_stat(
            stats, ("system.cpu.lsq.sbufferFullCycles",), tid
        ),
        "rob_borrow_changes": _thread_stat(
            stats, ("system.cpu.commit.ROBBorrowingStateChange",), tid
        ),
        "lq_borrow_changes": _thread_stat(
            stats, ("system.cpu.lsq.lqBorrowingStateChange",), tid
        ),
        "sq_borrow_changes": _thread_stat(
            stats, ("system.cpu.lsq.sqBorrowingStateChange",), tid
        ),
        "preg_donor_cycles": _thread_stat(
            stats, ("system.cpu.rename.pregDonorCycles",), tid
        ),
        "no_progress_max_cycles": _thread_stat(
            stats, ("system.cpu.noProgressMaxCycles",), tid
        ),
        "dominant_stall_source": dominant_source,
        "dominant_stall_reason": dominant_reason,
        "dominant_stall_events": dominant_events,
        "all_stall_events": stall_events,
    }


def causal_attribution(manifest: Manifest) -> dict[str, Any]:
    rows: list[dict[str, Any]] = []
    metadata = {}
    for scenario, pair_input in (("PairA", manifest.pair_a), ("PairB", manifest.pair_b)):
        stats = read_stats(
            pair_input.stats, last_block="progress" in (manifest.fairness or {})
        )
        totals = {
            "rename": sum(
                _thread_stat(stats, ("system.cpu.rename.renamedInsts",), tid) or 0
                for tid in pair_input.tids
            ),
            "dispatch": sum(
                _thread_stat(stats, ("system.cpu.iew.dispatchedInsts",), tid) or 0
                for tid in pair_input.tids
            ),
            "commit": sum(
                _thread_stat(stats, COMMITTED_STATS, tid) or 0
                for tid in pair_input.tids
            ),
            "iq": sum(
                value
                for name, value in stats.items()
                if name.startswith("system.cpu.scheduler.")
                and ".instsNum::" in name
            ),
        }
        metadata[scenario] = {
            "lq_avg_entries_all_threads": stats.get("system.cpu.lsq.lqAvgEntryNum"),
            "sq_avg_entries_all_threads": stats.get("system.cpu.lsq.sqAvgEntryNum"),
            "sbuffer_avg_entries_all_threads": stats.get(
                "system.cpu.lsq.sbufferAvgEntryNum"
            ),
        }
        for index, tid in enumerate(pair_input.tids):
            row = _causal_thread_row(
                stats,
                pair=manifest.pair,
                scenario=scenario,
                tid=tid,
                workload=manifest.threads[index].name,
                total_renamed=totals["rename"],
                total_dispatched=totals["dispatch"],
                total_committed=totals["commit"],
                total_iq=totals["iq"],
            )
            row.update(
                {
                    "lq_avg_entries_all_threads": metadata[scenario][
                        "lq_avg_entries_all_threads"
                    ],
                    "sq_avg_entries_all_threads": metadata[scenario][
                        "sq_avg_entries_all_threads"
                    ],
                    "sbuffer_avg_entries_all_threads": metadata[scenario][
                        "sbuffer_avg_entries_all_threads"
                    ],
                }
            )
            rows.append(row)
    return {"pair": manifest.pair, "rows": rows, "metadata": metadata}


def compute(manifest: Manifest) -> dict[str, Any]:
    config_audit = audit_pair_configs(manifest)
    fairness = manifest.fairness or {}
    progress = "progress" in fairness
    pair_a_stats = read_stats(manifest.pair_a.stats, last_block=progress)
    pair_b_stats = read_stats(manifest.pair_b.stats, last_block=progress)

    thread_rows: list[dict[str, Any]] = []
    for index, thread in enumerate(manifest.threads):
        full1 = measure(thread.full1.stats, thread.full1.tid, thread.name)
        solo_a = measure(thread.solo_a.stats, thread.solo_a.tid, thread.name, progress=progress)
        solo_b = measure(thread.solo_b.stats, thread.solo_b.tid, thread.name, progress=progress)
        pair_a = measure(manifest.pair_a.stats, manifest.pair_a.tids[index], thread.name,
                         progress=progress, stats=pair_a_stats)
        pair_b = measure(manifest.pair_b.stats, manifest.pair_b.tids[index], thread.name,
                         progress=progress, stats=pair_b_stats)
        no_progress_a = _thread_stat(
            pair_a_stats, ("system.cpu.noProgressMaxCycles",),
            manifest.pair_a.tids[index],
        )
        no_progress_b = _thread_stat(
            pair_b_stats, ("system.cpu.noProgressMaxCycles",),
            manifest.pair_b.tids[index],
        )

        s_i_a = _ratio(pair_a.ipc, solo_a.ipc, f"{thread.name}: S_i^A")
        s_i_b = _ratio(pair_b.ipc, solo_b.ipc, f"{thread.name}: S_i^B")
        thread_rows.append(
            {
                "pair": manifest.pair,
                "thread_id": thread.id,
                "workload": thread.name,
                "full1_ipc": full1.ipc,
                "solo_a_ipc": solo_a.ipc,
                "solo_b_ipc": solo_b.ipc,
                "pair_a_ipc": pair_a.ipc,
                "pair_b_ipc": pair_b.ipc,
                "s_i_a": s_i_a,
                "d_i_a": slowdown(s_i_a),
                "s_i_b": s_i_b,
                "d_i_b": slowdown(s_i_b),
                "e_i_a": _ratio(pair_a.ipc, full1.ipc, f"{thread.name}: E_i^A"),
                "e_i_b": _ratio(pair_b.ipc, full1.ipc, f"{thread.name}: E_i^B"),
                "p_i_a": _ratio(solo_a.ipc, full1.ipc, f"{thread.name}: P_i^A"),
                "p_i_b": _ratio(solo_b.ipc, full1.ipc, f"{thread.name}: P_i^B"),
                "partition_cost_i": _ratio(
                    solo_b.ipc, full1.ipc, f"{thread.name}: PartitionCost"
                ),
                "no_progress_max_cycles_a": no_progress_a,
                "no_progress_max_cycles_b": no_progress_b,
            }
        )
        if progress:
            target = (manifest.measurement or {}).get("target_insts")
            for key, solo, paired in (("a", solo_a, pair_a), ("b", solo_b, pair_b)):
                row = thread_rows[-1]
                row[f"solo_{key}_sibling_commits"] = solo.sibling_commits
                row[f"target_completion_ratio_{key}"] = (
                    paired.committed_insts / target if target else None
                )
                row[f"target_reached_{key}"] = (
                    paired.committed_insts >= target if target else None
                )

    no_progress_values_a = [
        row["no_progress_max_cycles_a"]
        for row in thread_rows
        if row["no_progress_max_cycles_a"] is not None
    ]
    no_progress_values_b = [
        row["no_progress_max_cycles_b"]
        for row in thread_rows
        if row["no_progress_max_cycles_b"] is not None
    ]

    full1_ipc_sum = sum(row["full1_ipc"] for row in thread_rows)
    pair_a_ipc_sum = sum(row["pair_a_ipc"] for row in thread_rows)
    pair_b_ipc_sum = sum(row["pair_b_ipc"] for row in thread_rows)
    solo_b_ipc_sum = sum(row["solo_b_ipc"] for row in thread_rows)

    result = {
        "pair": manifest.pair,
        "config_audit": config_audit,
        "measurement": manifest.measurement,
        "threads": thread_rows,
        "summary": {
            "pair": manifest.pair,
            **_pair_metrics((row["s_i_a"] for row in thread_rows), "a"),
            **_pair_metrics((row["s_i_b"] for row in thread_rows), "b"),
            "max_no_progress_a": (
                max(no_progress_values_a) if no_progress_values_a else None
            ),
            "max_no_progress_b": (
                max(no_progress_values_b) if no_progress_values_b else None
            ),
            "pair_a_full1_efficiency": _ratio(pair_a_ipc_sum, full1_ipc_sum, "PairA/Full1"),
            "pair_b_full1_efficiency": _ratio(pair_b_ipc_sum, full1_ipc_sum, "PairB/Full1"),
            "solo_b_full1_partition_cost": _ratio(solo_b_ipc_sum, full1_ipc_sum, "SoloB/Full1"),
            "partition_cost_b": _ratio(solo_b_ipc_sum, full1_ipc_sum, "PartitionCost^B"),
        },
        "causal": causal_attribution(manifest),
    }
    if fairness:
        result["fairness"] = fairness
    if "slowdown_limit" in fairness:
        result["slowdown_limits"] = evaluate_limits(
            manifest.pair,
            thread_rows,
            manifest.pair_a.tids,
            manifest.pair_b.tids,
            fairness["slowdown_limit"],
        )
    if progress:
        result["progress_summary"] = []
        result["progress_windows"] = []
        for mode, ref, stats in (
            ("A", manifest.pair_a, pair_a_stats), ("B", manifest.pair_b, pair_b_stats)
        ):
            config, _ = _read_config(ref.config)
            period = config.get("smtProgressInterval", "")
            if not period.isdecimal():
                raise FairnessError(f"missing or invalid smtProgressInterval in {ref.config}")
            # Pair samples require both vector entries and one shared cycle count.
            cycles = next((stats[k] for k in CYCLE_STATS if k in stats), None)
            counts = [stats.get(f"{COMMITTED_STATS[0]}::{i}") for i in (0, 1)]
            if not cycles or None in counts:
                raise FairnessError(f"missing core cycles or per-TID commits in {ref.stats}")
            summary, windows = evaluate_progress(
                pair=manifest.pair, mode=mode, stats=ref.stats, tids=ref.tids,
                threads=thread_rows, period=int(period), cycles=cycles, counts=counts,
                settings=fairness["progress"], limit=fairness.get("slowdown_limit"),
            )
            result["progress_summary"].append(summary)
            result["progress_windows"].extend(windows)
            for metric, _ in PROGRESS_METRICS:
                result["summary"][f"{metric}_{mode.lower()}"] = summary[metric]
    return result


def _bootstrap_mean_ci(values: list[float], seed: int) -> tuple[float, float]:
    if not values:
        raise FairnessError("bootstrap interval requires at least one value")
    if len(values) == 1:
        return values[0], values[0]
    rng = random.Random(seed)
    means = []
    for _ in range(1000):
        sample = [values[rng.randrange(len(values))] for _ in values]
        means.append(sum(sample) / len(sample))
    return _percentile(means, 0.025), _percentile(means, 0.975)


def _pareto_frontier(summaries: list[dict[str, Any]]) -> set[str]:
    frontier = set()
    for candidate in summaries:
        dominated = False
        for other in summaries:
            if other["pair"] == candidate["pair"]:
                continue
            no_worse = (
                other["stp_a"] >= candidate["stp_a"]
                and other["f_min_a"] >= candidate["f_min_a"]
                and other["pair_a_full1_efficiency"]
                >= candidate["pair_a_full1_efficiency"]
            )
            strictly_better = (
                other["stp_a"] > candidate["stp_a"]
                or other["f_min_a"] > candidate["f_min_a"]
                or other["pair_a_full1_efficiency"]
                > candidate["pair_a_full1_efficiency"]
            )
            if no_worse and strictly_better:
                dominated = True
                break
        if not dominated:
            frontier.add(candidate["pair"])
    return frontier


PROGRESS_METRICS = (
    ("window_f_mean", "higher"),
    ("window_f_p05", "higher"),
    ("window_f_min", "higher"),
    ("window_dmax_p95", "lower"),
    ("window_dmax_p99", "lower"),
    ("progress_f_final", "higher"),
    ("max_progress_gap", "lower"),
    ("time_violation_rate", "lower"),
    ("max_violation_cycles", "lower"),
    ("zero_progress_windows", "lower"),
)


LONG_TAIL_METRICS = (
    ("stp_a", "PairA STP", "higher", 1),
    ("f_min_a", "PairA F_min", "higher", 2),
    ("d_max_a", "PairA D_max", "lower", 3),
    ("u_a", "PairA U", "lower", 4),
    ("max_no_progress_a", "PairA max no-progress cycles", "lower", 5),
    ("pair_a_full1_efficiency", "PairA / Full1 efficiency", "higher", 6),
    ("stp_b", "PairB STP", "higher", 7),
    ("f_min_b", "PairB F_min", "higher", 8),
    ("d_max_b", "PairB D_max", "lower", 9),
    ("u_b", "PairB U", "lower", 10),
    ("max_no_progress_b", "PairB max no-progress cycles", "lower", 11),
    ("pair_b_full1_efficiency", "PairB / Full1 efficiency", "higher", 12),
    ("partition_cost_b", "SpMT PartitionCost", "higher", 13),
)


def aggregate_results(results: list[dict[str, Any]]) -> dict[str, Any]:
    if not results:
        raise FairnessError("no pair results to aggregate")
    fairness = results[0].get("fairness")
    if any(result.get("fairness") != fairness for result in results):
        raise FairnessError(
            "all pairs must use the same slowdown limit and thresholds and progress settings"
        )
    summaries = [result["summary"] for result in results]
    frontier = _pareto_frontier(summaries)
    for summary in summaries:
        summary["pareto_frontier"] = summary["pair"] in frontier

    long_tail = []
    metrics = list(LONG_TAIL_METRICS)
    if fairness and "progress" in fairness:
        for mode in ("a", "b"):
            for metric, direction in PROGRESS_METRICS:
                metrics.append((f"{metric}_{mode}", f"Pair{mode.upper()} {metric}",
                                direction, len(metrics) + 1))
    for key, label, direction, seed in metrics:
        entries = [
            (summary["pair"], summary[key])
            for summary in summaries
            if summary.get(key) is not None
        ]
        if not entries:
            long_tail.append(
                {
                    "metric": key,
                    "label": label,
                    "mean": None,
                    "p95": None,
                    "p99": None,
                    "ci_low": None,
                    "ci_high": None,
                    "worst_pair": "",
                    "samples": 0,
                }
            )
            continue
        values = [value for _, value in entries]
        worst = min(entries, key=lambda item: item[1]) if direction == "higher" else max(
            entries, key=lambda item: item[1]
        )
        ci_low, ci_high = _bootstrap_mean_ci(values, seed)
        long_tail.append(
            {
                "metric": key,
                "label": label,
                "mean": sum(values) / len(values),
                "p95": _percentile(values, 0.95),
                "p99": _percentile(values, 0.99),
                "ci_low": ci_low,
                "ci_high": ci_high,
                "worst_pair": worst[0],
                "samples": len(values),
            }
        )
    aggregate = {"pairs": results, "long_tail": long_tail}
    if fairness and "slowdown_limit" in fairness:
        rows = [row for result in results for row in result["slowdown_limits"]]
        aggregate["threshold_sweep"] = threshold_sweep(
            rows, fairness["slowdown_thresholds"]
        )
    return aggregate


def _write_csv(path: Path, rows: list[dict[str, Any]]) -> None:
    if not rows:
        raise FairnessError("cannot write an empty CSV")
    with path.open("w", encoding="utf-8", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


def _fmt(value: float | None) -> str:
    return f"{value:.6f}" if value is not None else "N/A"


def _fmt_optional(value: Any) -> str:
    return _fmt(value) if isinstance(value, float) else "N/A"


def write_batch_outputs(results: list[dict[str, Any]], output_dir: Path) -> None:
    output_dir.mkdir(parents=True, exist_ok=True)
    aggregate = aggregate_results(results)
    threads = [row for result in results for row in result["threads"]]
    summaries = [result["summary"] for result in results]
    causal_rows = [row for result in results for row in result["causal"]["rows"]]
    _write_csv(output_dir / "pair_metrics.csv", threads)
    _write_csv(output_dir / "summary.csv", summaries)
    _write_csv(output_dir / "long_tail.csv", aggregate["long_tail"])
    _write_csv(output_dir / "causal_metrics.csv", causal_rows)
    if "progress_summary" in results[0]:
        for name in ("progress_summary", "progress_windows"):
            _write_csv(output_dir / f"{name}.csv", [row for r in results for row in r[name]])
    if "threshold_sweep" in aggregate:
        limits = [row for result in results for row in result["slowdown_limits"]]
        _write_csv(output_dir / "slowdown_limits.csv", limits)
        _write_csv(output_dir / "threshold_sweep.csv", aggregate["threshold_sweep"])
    (output_dir / "results.json").write_text(
        json.dumps(aggregate, indent=2, ensure_ascii=False, default=str) + "\n",
        encoding="utf-8",
    )

    lines = [
        "# SMT Fairness Summary",
        "",
        "This report includes the requested scenario rows, pair metrics,",
        "long-tail statistics, Pareto flags, no-progress intervals, and",
        "per-thread causal attribution.",
        "",
    ]
    measurement_specs = {
        json.dumps(result.get("measurement"), sort_keys=True, ensure_ascii=False)
        for result in results
    }
    if len(measurement_specs) == 1:
        measurement = results[0].get("measurement")
        if measurement:
            lines.extend(
                [
                    "Measurement: mode={mode}, target_insts={target}".format(
                        mode=measurement.get("mode", "unspecified"),
                        target=measurement.get("target_insts", "unspecified"),
                    ),
                    "",
                ]
            )
    lines.extend(
        [
            "Pair configuration audit: passed. PairA/PairB/SoloA/SoloB share",
            "the same production microarchitecture fields; only the expected",
            "Dynamic SMT and SpMT policy fields differ.",
            "",
        ]
    )
    lines.extend([
        "## Pair metrics",
        "",
        "| Pair | STP_A | F_min_A | D_max_A | U_A | STP_B | F_min_B | "
        "D_max_B | U_B | PairA/Full1 | PairB/Full1 | PartitionCost | Pareto |",
        "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |",
    ])
    for summary in summaries:
        lines.append(
            f"| {summary['pair']} | {_fmt(summary['stp_a'])} | "
            f"{_fmt(summary['f_min_a'])} | {_fmt(summary['d_max_a'])} | "
            f"{_fmt(summary['u_a'])} | {_fmt(summary['stp_b'])} | "
            f"{_fmt(summary['f_min_b'])} | {_fmt(summary['d_max_b'])} | "
            f"{_fmt(summary['u_b'])} | "
            f"{_fmt(summary['pair_a_full1_efficiency'])} | "
            f"{_fmt(summary['pair_b_full1_efficiency'])} | "
            f"{_fmt(summary['partition_cost_b'])} | "
            f"{'yes' if summary['pareto_frontier'] else 'no'} |"
        )

    if "threshold_sweep" in aggregate:
        lines.extend([
            "",
            "## Maximum tolerable slowdown",
            "",
            "Observed IPC slowdown; equality passes. N/A for unbounded slowdown "
            "(zero progress) counts as FAIL. Excess is a fraction of the limit.",
            "",
            "| Pair | Mode | Baseline | D0 | D1 | D_max | Limit | Margin | "
            "Excess | Status | Worst TID |",
            "| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- | --- |",
        ])
        for row in limits:
            worst = row["worst_tid"]
            lines.append(
                f"| {row['pair']} | {row['mode']} | {row['baseline']} | "
                f"{_fmt(row['d0'])} | {_fmt(row['d1'])} | {_fmt(row['d_max'])} | "
                f"{row['limit']} | {_fmt(row['margin'])} | {_fmt(row['excess'])} | "
                f"{row['status']} | {worst if worst is not None else 'tie'} |"
            )
        lines.extend([
            "",
            "### Slowdown threshold sweep",
            "",
            "| Mode | Baseline | Limit | Violated pairs | Valid pairs | "
            "Violation rate |",
            "| --- | --- | ---: | ---: | ---: | ---: |",
        ])
        for row in aggregate["threshold_sweep"]:
            lines.append(
                f"| {row['mode']} | {row['baseline']} | {row['limit']} | "
                f"{row['violated_pairs']} | {row['valid_pairs']} | "
                f"{row['violation_rate']:.2%} |"
            )

    if "progress_summary" in results[0]:
        lines.extend([
            "",
            "## Dynamic progress",
            "",
            "Window statistics cover simultaneous activity. Cumulative progress "
            "covers the full ROI, including the tail. Gap is in equivalent Solo cycles.",
            "",
            "| Pair | Mode | Valid windows | F p05 | F min | Final F | Max gap | "
            "Time over limit | Longest violation (cycles) | Zero windows |",
            "| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
        ])
        for result in results:
            for row in result["progress_summary"]:
                rate = row["time_violation_rate"]
                longest = row["max_violation_cycles"]
                lines.append(
                    f"| {row['pair']} | {row['mode']} | {row['valid_windows']}/{row['total_windows']} | "
                    f"{_fmt(row['window_f_p05'])} | {_fmt(row['window_f_min'])} | "
                    f"{_fmt(row['progress_f_final'])} | {_fmt(row['max_progress_gap'])} | "
                    f"{format(rate, '.2%') if rate is not None else 'N/A'} | "
                    f"{longest if longest is not None else 'N/A'} | {row['zero_progress_windows']} |"
                )
        if any(t[f"solo_{m}_sibling_commits"] for t in threads for m in ("a", "b")):
            lines.extend([
                "",
                "Warning: a Solo sibling committed instructions during the ROI. "
                "Check the sibling counts in pair_metrics.csv before interpreting slowdown.",
            ])

    lines.extend(
        [
            "",
            "## Long-tail summary",
            "",
            "| Metric | Mean | p95 | p99 | 95% CI | Worst pair |",
            "| --- | ---: | ---: | ---: | ---: | --- |",
        ]
    )
    for row in aggregate["long_tail"]:
        lines.append(
            f"| {row['label']} | {_fmt_optional(row['mean'])} | "
            f"{_fmt_optional(row['p95'])} | {_fmt_optional(row['p99'])} | "
            f"[{_fmt_optional(row['ci_low'])}, {_fmt_optional(row['ci_high'])}] | "
            f"{row['worst_pair'] or 'N/A'} |"
        )

    lines.extend(
        [
            "",
            "## Per-thread causal attribution",
            "",
            "| Pair | Scenario | Thread | Commit share | Dispatch share | "
            "IQ share | ROB full | LQ full | Max no-progress | Dominant stall |",
            "| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |",
        ]
    )
    for row in causal_rows:
        dominant = row["dominant_stall_reason"]
        if row["dominant_stall_source"]:
            dominant = f"{row['dominant_stall_source']}.{dominant}"
        lines.append(
            f"| {row['pair']} | {row['scenario']} | {row['thread_id']} | "
            f"{_fmt_optional(row['commit_share'])} | "
            f"{_fmt_optional(row['dispatch_share'])} | "
            f"{_fmt_optional(row['iq_share'])} | "
            f"{_fmt_optional(row['rob_full_cycles'])} | "
            f"{_fmt_optional(row['lsq_full_cycles'])} | "
            f"{_fmt_optional(row['no_progress_max_cycles'])} | "
            f"{dominant or 'N/A'} |"
        )

    lines.extend(
        [
            "",
            "Queue activity uses per-tid scheduler `instsNum`; residual pressure",
            "uses per-tid ROB/LSQ full cycles. LQ/SQ/SBuffer average occupancy",
            "is included in `causal_metrics.csv` as all-thread metadata, not as",
            "a per-thread result.",
            "",
        ]
    )
    (output_dir / "fairness_report.md").write_text("\n".join(lines), encoding="utf-8")


def write_outputs(result: dict[str, Any], output_dir: Path) -> None:
    write_batch_outputs([result], output_dir)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path, help="pair experiment manifest JSON")
    parser.add_argument("--output-dir", type=Path, default=Path("smt-fairness-results"))
    args = parser.parse_args(argv)
    try:
        manifests = load_manifests(args.manifest.resolve())
        results = [compute(manifest) for manifest in manifests]
        write_batch_outputs(results, args.output_dir.resolve())
    except FairnessError as exc:
        parser.error(str(exc))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
