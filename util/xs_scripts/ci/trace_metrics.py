"""Extract verified post-warmup trace ROI metrics for CI artifact export."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import re
import secrets
import shlex
import stat
import statistics
import sys

from .benchmarks import resolve_benchmark

SUMMARY_SCHEMA_VERSION = 1
MIN_ROI_COVERAGE_RATIO = 0.99
MAX_ROI_COVERAGE_RATIO = 1.05

CPU = "system.cpu."
BP = CPU + "branchPred."
FETCH = CPU + "fetch."
L2_DIRECT = re.compile(
    r"(system\.l2(?:_caches)?)\.demand(Misses|Hits|Accesses)::(.+)"
)
L2_SLICES_ALL = re.compile(
    r"(system\.l2_wrappers\.slices\d*\.inner_cache)\."
    r"demand(Misses|Hits|Accesses)::(.+)"
)

PUBLIC_METADATA_KEYS = (
    "commit",
    "commit_short",
    "config_name",
    "branch",
    "run_number",
    "workflow_run_id",
    "timestamp",
    "coverage",
)
PUBLIC_MANIFEST_NOTE_KEYS = frozenset(
    {"window_cap", "policy", "window_policy", "suite", "version"}
)

# Direct counters scaled per 1,000 ROI instructions (MPKI).
MPKI = {
    "branch_mpki": BP + "branchClassCountsTotal",
    "commit_branch_mpki": CPU + "commit.branchMispredicts",
    "cond_mpki": BP + "branchClassMisses::cond_branch",
    "indirect_jump_mpki": BP + "branchClassMisses::indirect_jump",
    "indirect_call_mpki": BP + "branchClassMisses::indirect_call",
    "return_mpki": BP + "branchClassMisses::return",
    "s3_wrong_mbtb_mpki": BP + "s3PredWrongMbtb",
    "s3_wrong_tage_mpki": BP + "s3PredWrongTage",
    "s3_wrong_ittage_mpki": BP + "s3PredWrongIttage",
    "s3_wrong_ras_mpki": BP + "s3PredWrongRas",
    "s1_wrong_abtb_mpki": BP + "s1PredWrongAbtb",
    "s1_wrong_ubtb_mpki": BP + "s1PredWrongUbtb",
    "s1_wrong_ft_mpki": BP + "s1PredWrongFallthrough",
    "mbtb_taken_miss_mpki": BP + "mbtb.allBranchMissTakens",
    "abtb_taken_miss_mpki": BP + "abtb.allBranchMissTakens",
    "override_mpki": BP + "overrideCount",
    "override_bubble_mpki": BP + "overrideBubbleNum",
}
CACHE_MPKI = {
    "l1i_mpki": CPU + "icache.demandMisses::total",
    "l1d_mpki": CPU + "dcache.demandMisses::total",
    "l2_inst_mpki": "system.l2.demandMisses::cpu.inst",
    "l2_data_mpki": "system.l2.demandMisses::cpu.data",
    "l2_total_mpki": "system.l2.demandMisses::total",
    "l3_mpki": "system.l3.demandMisses::total",
}
HEALTH_MPKI = {
    "ctrl_squash_decode_mpki": BP + "controlSquashFromDecode",
    "ctrl_squash_commit_mpki": BP + "controlSquashFromCommit",
    "non_ctrl_squash_mpki": BP + "nonControlSquash",
    "trap_squash_mpki": BP + "trapSquash",
}
RATIOS = {
    "icache_stall_ratio": FETCH + "icacheStallCycles",
    "ftq_not_valid_ratio": BP + "ftqNotValid",
    "fsq_hungry_ratio": BP + "fsqFullFetchHungry",
}
HEALTH_COUNTS = {
    "trace_meta_cleanup_calls": FETCH + "traceMetaCleanupSquashCalls",
    "trace_meta_cleanup_entries": FETCH + "traceMetaCleanupSquashEntries",
    "mixed_encoding_pc": CPU + "traceReader.stats.mixedEncodingPc",
    "buffer_underruns": CPU + "traceReader.stats.bufferUnderruns",
}

TOPDOWN_COUNTERS = {
    "committed_ops": CPU + "committedOps",
    "committed_insts": CPU + "committedInsts",
    "dispatched_ops": CPU + "iew.dispatchedOps",
    "dispatched_insts": CPU + "iew.dispatchedInsts",
    "fetch": FETCH + "fetchBubbles",
    "fetch_max": FETCH + "fetchBubbles_max",
    "recovery": CPU + "commit.recovery_bubble",
    "exec_stall": CPU + "scheduler.exec_stall_cycle",
    "mem_load": CPU + "scheduler.memstall_any_load",
    "mem_store": CPU + "scheduler.memstall_any_store",
}
TOPDOWN_NATIVE = {
    "td_retiring": CPU + "baseRetiring",
    "td_frontend": CPU + "frontendBound",
    "td_frontend_latency": CPU + "frontendLatencyBound",
    "td_bad_spec": CPU + "badSpecBound",
    "td_backend": CPU + "backendBound",
    "td_core_bound": CPU + "coreBound",
    "td_mem_bound": CPU + "memoryBound",
}
CACHE_ACCESS_COUNTERS = {
    CPU + "icache.demandAccesses::total",
    CPU + "icache.demandHits::total",
    CPU + "dcache.demandAccesses::total",
    CPU + "dcache.demandHits::total",
    "system.l3.demandAccesses::total",
    "system.l3.demandHits::total",
}

DIRECT_MPKI = MPKI | CACHE_MPKI | HEALTH_MPKI
METRIC_AGG = {
    "ipc": "harmonic_ipc",
    "cpi": "mean",
    "sim_insts": "sum",
    "num_cycles": "sum",
    "roi_host_seconds": "sum",
    "total_host_seconds": "sum",
    "host_kips": "mean",
    **dict.fromkeys(MPKI, "mean"),
    "fetch_nisn_mean": "cycle_weighted",
    **dict.fromkeys(RATIOS, "cycle_weighted"),
    **dict.fromkeys(CACHE_MPKI, "mean"),
    "td_retiring": "slot_weighted",
    "td_frontend": "slot_weighted",
    "td_frontend_latency": "cycle_weighted",
    "td_bad_spec": "slot_weighted",
    "td_backend": "slot_weighted",
    "td_core_bound": "slot_weighted",
    "td_mem_bound": "slot_weighted",
    **dict.fromkeys(HEALTH_MPKI, "mean"),
    **dict.fromkeys(HEALTH_COUNTS, "sum"),
}

COUNTERS = (
    set(DIRECT_MPKI.values())
    | set(RATIOS.values())
    | set(HEALTH_COUNTS.values())
    | set(TOPDOWN_COUNTERS.values())
    | set(TOPDOWN_NATIVE.values())
    | CACHE_ACCESS_COUNTERS
    | {
        "simInsts",
        "simTicks",
        "finalTick",
        CPU + "numCycles",
        "hostSeconds",
        FETCH + "cycles",
        FETCH + "insts",
        FETCH + "nisnDist::mean",
    }
)


def finite(value):
    return value if math.isfinite(value) else None


def ratio(numerator, denominator, scale=1.0):
    if numerator is None or not denominator or not math.isfinite(denominator):
        return None
    if scale == 1.0:
        return finite(numerator / denominator)
    return finite((scale * numerator) / denominator)


def sum_present(*values):
    if any(value is None for value in values):
        return None
    return finite(sum(values))


def negate(value):
    return None if value is None else -value


def within_dir(path: Path, base: Path) -> bool:
    try:
        return path.resolve().is_relative_to(base.resolve())
    except OSError:
        return False


def read_cpu_config(
    stats_file: Path, root_dir: Path | None = None
) -> tuple[int, int | None, int | None]:
    """Read (decodeWidth, warmupInstCount, max_insts_any_thread) if present."""
    cfg = stats_file.parent / "config.ini"
    base = (
        root_dir.resolve()
        if root_dir is not None
        else stats_file.parent.resolve()
    )
    width = 8
    warmup = None
    max_insts = None
    try:
        if not cfg.is_file() or not cfg.resolve().is_relative_to(base):
            return width, warmup, max_insts
    except OSError:
        return width, warmup, max_insts
    in_cpu = False
    try:
        lines = cfg.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return width, warmup, max_insts
    for raw in lines:
        line = raw.strip()
        if not line or line.startswith(("#", ";")):
            continue
        if line.startswith("[") and line.endswith("]"):
            in_cpu = line == "[system.cpu]"
            continue
        if not in_cpu or "=" not in line:
            continue
        key, val = line.split("=", 1)
        key = key.strip()
        val = val.strip()
        try:
            parsed = int(val)
        except ValueError:
            continue
        if key == "decodeWidth" and parsed > 0:
            width = parsed
        elif key == "warmupInstCount" and parsed >= 0:
            warmup = parsed
        elif key == "max_insts_any_thread" and parsed >= 0:
            max_insts = parsed
    return width, warmup, max_insts


def topdown_metrics(stats, insts, cycles, issue_width=8):
    committed = (
        stats[TOPDOWN_COUNTERS["committed_ops"]]
        if TOPDOWN_COUNTERS["committed_ops"] in stats
        else stats[TOPDOWN_COUNTERS["committed_insts"]]
        if TOPDOWN_COUNTERS["committed_insts"] in stats
        else insts
    )
    dispatched = (
        stats[TOPDOWN_COUNTERS["dispatched_ops"]]
        if TOPDOWN_COUNTERS["dispatched_ops"] in stats
        else stats[TOPDOWN_COUNTERS["dispatched_insts"]]
        if TOPDOWN_COUNTERS["dispatched_insts"] in stats
        else None
    )
    fetch = stats.get(TOPDOWN_COUNTERS["fetch"])
    fetch_max = stats.get(TOPDOWN_COUNTERS["fetch_max"])
    recovery = stats.get(TOPDOWN_COUNTERS["recovery"])
    exec_stall = stats.get(TOPDOWN_COUNTERS["exec_stall"])
    memory = sum_present(
        stats.get(TOPDOWN_COUNTERS["mem_load"]),
        stats.get(TOPDOWN_COUNTERS["mem_store"]),
    )
    slots = issue_width * cycles
    fb_retiring = ratio(committed, slots)
    fb_frontend = ratio(fetch, slots)
    fb_frontend_latency = ratio(fetch_max, cycles)
    bad_num = sum_present(dispatched, negate(committed), recovery)
    if bad_num is not None:
        bad_num = max(0.0, bad_num)
    fb_bad_spec = ratio(bad_num, slots)
    used = sum_present(fb_retiring, fb_frontend, fb_bad_spec)
    fb_backend = None if used is None else finite(1.0 - used)

    fallback = {
        "td_retiring": fb_retiring,
        "td_frontend": fb_frontend,
        "td_frontend_latency": fb_frontend_latency,
        "td_bad_spec": fb_bad_spec,
        "td_backend": fb_backend,
    }
    result = {}
    for key in (
        "td_retiring",
        "td_frontend",
        "td_frontend_latency",
        "td_bad_spec",
        "td_backend",
    ):
        native = TOPDOWN_NATIVE[key]
        result[key] = stats[native] if native in stats else fallback[key]

    td_backend = result["td_backend"]
    raw_core = sum_present(exec_stall, negate(memory))
    raw_total = sum_present(raw_core, memory)
    for key, part in (("td_core_bound", raw_core), ("td_mem_bound", memory)):
        native = TOPDOWN_NATIVE[key]
        if native in stats:
            result[key] = stats[native]
        elif (
            td_backend is None
            or part is None
            or raw_total is None
            or raw_total <= 0
        ):
            result[key] = None
        else:
            result[key] = finite(td_backend * part / raw_total)
    return result


def resolve_cache_misses(stats, prefix, req):
    """Return observed misses or provably zero misses omitted by nozero."""
    miss_key = f"{prefix}.demandMisses::{req}"
    if miss_key in stats:
        return stats[miss_key]
    acc = stats.get(f"{prefix}.demandAccesses::{req}")
    hits = stats.get(f"{prefix}.demandHits::{req}")
    if (
        acc is not None
        and hits is not None
        and acc >= 0
        and hits >= 0
        and math.isclose(acc, hits, rel_tol=0.0, abs_tol=1e-9)
    ):
        return 0.0
    if req != "total" and f"{prefix}.demandAccesses::{req}" not in stats:
        tot_acc = stats.get(f"{prefix}.demandAccesses::total")
        tot_hit = stats.get(f"{prefix}.demandHits::total")
        if (
            tot_acc is not None
            and tot_hit is not None
            and tot_acc >= 0
            and tot_hit >= 0
            and math.isclose(tot_acc, tot_hit, rel_tol=0.0, abs_tol=1e-9)
        ):
            return 0.0
        tot_miss = stats.get(f"{prefix}.demandMisses::total")
        if tot_miss is not None and tot_miss >= 0:
            sub_prefix = f"{prefix}.demandMisses::"
            others = [
                v
                for k, v in stats.items()
                if k.startswith(sub_prefix) and k != f"{sub_prefix}total"
            ]
            if all(v is not None and v >= 0 for v in others) and math.isclose(
                sum(others), tot_miss, rel_tol=0.0, abs_tol=1e-9
            ):
                return 0.0
    return None


def compute_total_host_seconds(blocks):
    """Sum hostSeconds across distinct reset intervals without double-count."""
    times = [block.get("hostSeconds") for block in blocks]
    if any(value is None for value in times):
        return None
    has_ticks = [
        block.get("finalTick") is not None
        and block.get("simTicks") is not None
        for block in blocks
    ]
    if all(has_ticks):
        grouped = []
        last_origin = None
        for block in blocks:
            origin = block["finalTick"] - block["simTicks"]
            if last_origin is None or not math.isclose(
                origin, last_origin, rel_tol=0.0, abs_tol=1.0
            ):
                grouped.append(block["hostSeconds"])
                last_origin = origin
            else:
                grouped[-1] = block["hostSeconds"]
        return sum_present(*grouped)
    if len(blocks) == 1:
        return sum_present(*times)
    return None


def _final_block_reset_status(blocks) -> bool | None:
    """Return True iff dumps show one reset tied to the warmup boundary."""
    if len(blocks) < 2:
        return False
    if any(
        block.get("finalTick") is None or block.get("simTicks") is None
        for block in blocks
    ):
        return None
    origins = []
    warmup_end_tick = None
    for block in blocks:
        origin = block["finalTick"] - block["simTicks"]
        if not origins or not math.isclose(
            origin, origins[-1], rel_tol=0.0, abs_tol=1.0
        ):
            origins.append(origin)
        if len(origins) == 1:
            warmup_end_tick = block["finalTick"]
    return (
        len(origins) == 2
        and origins[1] > origins[0] + 1.0
        and warmup_end_tick is not None
        and math.isclose(origins[1], warmup_end_tick, rel_tol=0.0, abs_tol=1.0)
    )


def stats_blocks(path):
    """Yield the relevant counters from each complete statistics block."""
    current = None
    with path.open(encoding="utf-8", errors="replace") as stream:
        for line in stream:
            if "Begin Simulation Statistics" in line:
                current = {}
            elif "End Simulation Statistics" in line:
                if current is not None:
                    yield current
                current = None
            elif current is not None:
                fields = line.split(maxsplit=2)
                if not fields:
                    continue
                name = fields[0]
                if (
                    name in COUNTERS
                    or L2_DIRECT.fullmatch(name)
                    or L2_SLICES_ALL.fullmatch(name)
                ):
                    try:
                        current[name] = finite(float(fields[1]))
                    except (IndexError, ValueError):
                        current[name] = None


def _parse_trace_stats_with_reset(
    path: Path, issue_width: int | None = None
) -> tuple[dict, bool | None]:
    blocks = list(stats_blocks(path))
    if not blocks:
        raise ValueError("no complete statistics block")
    stats = blocks[-1]
    insts = stats.get("simInsts")
    cycles = stats.get(CPU + "numCycles")
    if insts is None or cycles is None or insts <= 0 or cycles <= 0:
        raise ValueError("invalid ROI simInsts or numCycles")
    host_seconds = stats.get("hostSeconds")
    if issue_width is None:
        issue_width, _, _ = read_cpu_config(path)
    metrics = {
        "num_dumps": len(blocks),
        "sim_insts": insts,
        "num_cycles": cycles,
        "ipc": ratio(insts, cycles),
        "cpi": ratio(cycles, insts),
        "roi_host_seconds": host_seconds,
        "total_host_seconds": compute_total_host_seconds(blocks),
        "host_kips": ratio(insts, host_seconds, 0.001),
        "fetch_nisn_mean": stats.get(FETCH + "nisnDist::mean"),
    }
    for prefix, req in (
        (CPU + "icache", "total"),
        (CPU + "dcache", "total"),
        ("system.l3", "total"),
    ):
        miss_key = f"{prefix}.demandMisses::{req}"
        if miss_key not in stats:
            resolved = resolve_cache_misses(stats, prefix, req)
            if resolved is not None:
                stats[miss_key] = resolved
    slice_prefixes = sorted(
        {
            match[1]
            for name in stats
            if (match := L2_SLICES_ALL.fullmatch(name))
        }
    )
    if slice_prefixes:
        for suffix in ("cpu.inst", "cpu.data", "total"):
            resolved = [
                resolve_cache_misses(stats, pfx, suffix)
                for pfx in slice_prefixes
            ]
            stats["system.l2.demandMisses::" + suffix] = sum_present(*resolved)
    else:
        l2_prefix = (
            "system.l2_caches"
            if any(name.startswith("system.l2_caches.") for name in stats)
            else "system.l2"
        )
        for suffix in ("cpu.inst", "cpu.data", "total"):
            miss_key = "system.l2.demandMisses::" + suffix
            if l2_prefix != "system.l2" or miss_key not in stats:
                resolved = resolve_cache_misses(stats, l2_prefix, suffix)
                if resolved is not None:
                    stats[miss_key] = resolved
    has_fetch_stats = any(
        key.startswith(FETCH) and stats.get(key) is not None for key in stats
    )
    if has_fetch_stats and (FETCH + "icacheStallCycles") not in stats:
        stats[FETCH + "icacheStallCycles"] = 0.0
    has_trace_reader = any(
        key.startswith(CPU + "traceReader.stats.")
        and stats.get(key) is not None
        for key in stats
    )
    if has_fetch_stats and has_trace_reader:
        for cleanup_key in (
            FETCH + "traceMetaCleanupSquashCalls",
            FETCH + "traceMetaCleanupSquashEntries",
        ):
            if cleanup_key not in stats:
                stats[cleanup_key] = 0.0
    metrics.update(
        {
            key: ratio(stats.get(name), insts, 1000)
            for key, name in DIRECT_MPKI.items()
        }
    )
    metrics.update(
        {key: ratio(stats.get(name), cycles) for key, name in RATIOS.items()}
    )
    metrics.update(
        {key: stats.get(name) for key, name in HEALTH_COUNTS.items()}
    )
    metrics.update(topdown_metrics(stats, insts, cycles, issue_width))
    return metrics, _final_block_reset_status(blocks)


def parse_trace_stats_file(path: Path, issue_width: int | None = None) -> dict:
    """Read the final complete dump as ROI and sum host time over resets."""
    row, _ = _parse_trace_stats_with_reset(path, issue_width=issue_width)
    return row


def parse_metadata(archive_dir: Path) -> dict:
    """Read key-value metadata while skipping issue bullets and headings."""
    metadata = {}
    path = archive_dir / "metadata.txt"
    if path.is_file() and within_dir(path, archive_dir):
        for line in path.read_text(encoding="utf-8").splitlines():
            key, sep, value = line.partition(":")
            if sep and re.fullmatch(r"[\w.-]+", key.strip()):
                metadata[key.strip()] = value.strip()
    return metadata


def valid_trace_name(name):
    return name not in ("", ".", "..") and Path(name).name == name


def _sanitize_manifest_note(note: str) -> str | None:
    """Keep only allowlisted policy notes free of filesystem paths."""
    key, sep, value = note.partition(":")
    if not sep:
        return None
    norm_key = key.strip().lower()
    clean_val = value.strip()
    if norm_key not in PUBLIC_MANIFEST_NOTE_KEYS or not clean_val:
        return None
    if any(token in clean_val for token in ("/", "\\", "~")):
        return None
    return f"{key.strip()}: {clean_val}"


def _sanitize_failure_reason(error: Exception) -> str:
    """Return a path-free failure reason safe for public JSON artifacts."""
    if isinstance(error, FileNotFoundError):
        return "missing stats.txt"
    if isinstance(error, PermissionError):
        return "unreadable stats.txt"
    if isinstance(error, IsADirectoryError):
        return "invalid stats.txt"
    if isinstance(error, OSError):
        return error.strerror or type(error).__name__
    return str(error)


def _parse_checkpoints_file(archive_dir: Path):
    """Parse checkpoints.lst into (hash, names, samples, notes, windows_map)."""
    path = archive_dir / "checkpoints.lst"
    if not path.is_file() or not within_dir(path, archive_dir):
        return None, [], {}, [], {}
    data = path.read_bytes()
    names = {}
    samples = {}
    notes = []
    windows_by_trace = {}
    for line in data.decode("utf-8").splitlines():
        line = line.strip()
        if line.startswith("#"):
            note = _sanitize_manifest_note(line.removeprefix("#").strip())
            if note:
                notes.append(note)
            continue
        fields = line.split()
        if not fields:
            continue
        name = fields[0]
        if not valid_trace_name(name):
            continue
        names[name] = None
        if len(fields) >= 6:
            try:
                sample = int(fields[5])
                warmup = int(fields[3]) + int(fields[4])
            except ValueError:
                continue
            samples[name] = sample
            windows_by_trace[name] = (warmup, sample)
    return (
        hashlib.sha256(data).hexdigest(),
        list(names),
        samples,
        notes,
        windows_by_trace,
    )


def _summarize_windows(window_pairs):
    valid = [
        (w, s, (w or 0) + s)
        for w, s in window_pairs
        if w is not None and s is not None
    ]
    if not valid:
        return None
    return {
        f"{bound.__name__}_{key}": bound(values)
        for key, values in zip(("warmup", "sample", "total"), zip(*valid))
        for bound in (min, max)
    }


def passed_mtime(archive_dir):
    passed = archive_dir / "passed.lst"
    if not within_dir(passed, archive_dir):
        return None
    try:
        return passed.stat().st_mtime_ns
    except FileNotFoundError:
        return None


def stats_path(archive_dir, root, name):
    path = root / name / "stats.txt"
    if not path.is_file() and root != archive_dir:
        return archive_dir / name / "stats.txt"
    return path


def safe_stats_path(archive_dir, root, name):
    path = stats_path(archive_dir, root, name)
    if path.parent.is_symlink() or not within_dir(path, archive_dir):
        return None
    return path


def trace_candidates(archive_dir):
    root = archive_dir / "spec_all"
    nested = (
        sorted(
            path
            for path in root.glob("*/stats.txt")
            if not path.parent.is_symlink()
        )
        if not root.is_symlink() and within_dir(root, archive_dir)
        else []
    )
    direct = sorted(
        path
        for path in archive_dir.glob("*/stats.txt")
        if path.parent != root and not path.parent.is_symlink()
    )
    if not nested and (direct or not root.is_dir()):
        root = archive_dir
    mtime = passed_mtime(archive_dir)
    if mtime is not None:
        lines = (
            (archive_dir / "passed.lst")
            .read_text(encoding="utf-8")
            .splitlines()
        )
        names = dict.fromkeys(line.strip() for line in lines)
        return [name for name in names if valid_trace_name(name)], root, mtime
    names = dict.fromkeys(path.parent.name for path in nested + direct)
    return list(names), root, None


def find_weights(archive_dir, benchmark_type, weights_path):
    archived = archive_dir / "cluster.json"
    if weights_path is not None:
        return Path(weights_path)
    if benchmark_type:
        try:
            profile_weights = resolve_benchmark(benchmark_type).weights
        except (KeyError, ValueError):
            profile_weights = None
        else:
            if profile_weights is None:
                return None
            if archived.is_file() and within_dir(archived, archive_dir):
                return archived
            if profile_weights.is_file():
                return profile_weights
            raise ValueError(f"missing SimPoint weights for {benchmark_type}")
    if archived.is_file() and within_dir(archived, archive_dir):
        return archived
    return None


def read_weights(data):
    """Read SimPoint weights by workload and validate structure and range."""
    try:
        parsed = json.loads(data)
    except (TypeError, ValueError) as error:
        raise ValueError(f"invalid weights JSON: {error}") from error
    if not isinstance(parsed, dict) or not isinstance(
        parsed.get("workloads"), dict
    ):
        raise ValueError("weights JSON must map 'workloads' to an object")
    weights = {}
    seen = set()
    for workload, points in parsed["workloads"].items():
        if not isinstance(workload, str) or not isinstance(points, dict):
            raise ValueError(
                f"invalid workload entry in weights: {workload!r}"
            )
        weights[workload] = {}
        total = 0.0
        for name, point in points.items():
            if not isinstance(name, str) or not isinstance(point, dict):
                raise ValueError(f"invalid trace weight entry: {name!r}")
            raw_weight = point.get("rv64_weight")
            if isinstance(raw_weight, bool):
                raise ValueError(f"invalid trace weight: {name}")
            try:
                weight = float(raw_weight)
            except (OverflowError, TypeError, ValueError) as error:
                raise ValueError(f"invalid trace weight: {name}") from error
            if not math.isfinite(weight) or weight <= 0 or name in seen:
                raise ValueError(f"invalid or duplicate trace weight: {name}")
            seen.add(name)
            weights[workload][name] = weight
            total += weight
            if not math.isfinite(total):
                raise ValueError(
                    f"weight sum overflow for workload: {workload}"
                )
    return weights


def extra_args_window_overrides(
    extra_args: str,
) -> tuple[int | None, int | None, bool]:
    """Extract last warmup/maxinsts CLI overrides from archived extra_args.

    Returns (override_warmup, override_maxinsts, maxinsts_set), where
    maxinsts_set=True with override_maxinsts=None represents an explicit
    --maxinsts=0 / -I0 (unlimited).
    """
    if not extra_args:
        return None, None, False
    try:
        tokens = shlex.split(extra_args)
    except ValueError:
        return None, None, False
    warmup = None
    maxinsts = None
    maxinsts_set = False
    index = 0
    while index < len(tokens):
        tok = tokens[index]
        if tok == "--":
            break
        value = None
        kind = None
        if tok.startswith("--warmup-insts-no-switch="):
            kind, value = "warmup", tok.split("=", 1)[1]
        elif tok == "--warmup-insts-no-switch" and index + 1 < len(tokens):
            index += 1
            kind, value = "warmup", tokens[index]
        elif tok.startswith("--maxinsts="):
            kind, value = "maxinsts", tok.split("=", 1)[1]
        elif tok.startswith("-I="):
            kind, value = "maxinsts", tok.split("=", 1)[1]
        elif tok in ("--maxinsts", "-I") and index + 1 < len(tokens):
            index += 1
            kind, value = "maxinsts", tokens[index]
        elif tok.startswith("-I") and len(tok) > 2:
            kind, value = "maxinsts", tok[2:]
        if kind is not None and value is not None:
            try:
                parsed = int(value)
            except ValueError:
                parsed = None
            if parsed is not None and parsed >= 0:
                if kind == "warmup":
                    warmup = parsed
                elif kind == "maxinsts":
                    maxinsts_set = True
                    maxinsts = parsed if parsed > 0 else None
        index += 1
    return warmup, maxinsts, maxinsts_set


def _effective_window(
    name,
    windows_by_trace,
    samples,
    cfg_warmup,
    cfg_maxinsts,
    ov_warmup,
    ov_maxinsts,
    ov_maxinsts_set,
):
    """Resolve (warmup, sample) independently: config.ini > CLI > manifest."""
    base_warmup, base_sample = windows_by_trace.get(
        name, (None, samples.get(name))
    )
    eff_warmup = (
        cfg_warmup
        if cfg_warmup is not None
        else ov_warmup
        if ov_warmup is not None
        else base_warmup
    )
    if cfg_maxinsts is not None:
        eff_total = None if cfg_maxinsts == 0 else cfg_maxinsts
    elif ov_maxinsts_set:
        eff_total = ov_maxinsts
    elif base_sample is not None:
        eff_total = (base_warmup or 0) + base_sample
    else:
        eff_total = None
    if eff_total is None:
        return eff_warmup, None
    return eff_warmup, max(0, eff_total - (eff_warmup or 0))


def verify_trace_stats_file(
    path: Path,
    *,
    issue_width: int,
    exp_warmup: int | None,
    exp_sample: int | None,
) -> dict:
    """Parse stats.txt and enforce post-warmup reset and ROI window bounds."""
    row, reset_ok = _parse_trace_stats_with_reset(
        path, issue_width=issue_width
    )
    if exp_warmup is not None and exp_warmup > 0:
        if row["num_dumps"] < 2:
            raise ValueError(
                "missing post-warmup ROI dump "
                f"(warmup={exp_warmup}, dumps={row['num_dumps']})"
            )
        if reset_ok is not True:
            reason = (
                "final stats block was not reset after warmup"
                if reset_ok is False
                else "cannot verify post-warmup stats reset (missing ticks)"
            )
            raise ValueError(reason)
    if exp_sample is not None:
        if exp_sample <= 0:
            raise ValueError(
                "effective ROI window is zero "
                f"(warmup={exp_warmup}, sample={exp_sample})"
            )
        cov = row["sim_insts"] / exp_sample
        if cov < MIN_ROI_COVERAGE_RATIO:
            raise ValueError(
                f"ROI ended early: {int(row['sim_insts'])}/"
                f"{exp_sample} insts ({cov * 100:.2f}%)"
            )
        if cov > MAX_ROI_COVERAGE_RATIO:
            raise ValueError(
                "ROI exceeded expected window: "
                f"{int(row['sim_insts'])}/{exp_sample} insts "
                f"({cov * 100:.2f}%)"
            )
    return row


def load_archive_window_context(archive_dir: Path) -> tuple:
    """Load (windows_by_trace, samples, ov_warmup, ov_maxinsts, ov_set)."""
    archive_dir = Path(archive_dir).resolve()
    metadata = parse_metadata(archive_dir)
    _, _, samples, _, windows_by_trace = _parse_checkpoints_file(archive_dir)
    ov_warmup, ov_maxinsts, ov_maxinsts_set = extra_args_window_overrides(
        metadata.get("extra_args", "")
    )
    return windows_by_trace, samples, ov_warmup, ov_maxinsts, ov_maxinsts_set


def weighted_workloads(traces, weights, widths=None):
    result = {}
    for workload, points in weights.items():
        present = {name: w for name, w in points.items() if name in traces}
        if not present:
            continue
        selected_total = sum(present.values())
        full_total = sum(points.values())
        if not selected_total or not math.isfinite(selected_total):
            raise ValueError(f"invalid weight sum for workload: {workload}")
        norm_present = {
            name: w / selected_total for name, w in present.items()
        }
        row = {
            "weight_coverage": ratio(selected_total, full_total),
            "selected_weight": finite(selected_total),
            "total_weight": finite(full_total),
        }
        for key, agg_kind in METRIC_AGG.items():
            if agg_kind in ("cycle_weighted", "slot_weighted"):
                values = []
                for name, w in norm_present.items():
                    val = traces[name][key]
                    cpi = traces[name].get("cpi")
                    if val is None or cpi is None or cpi <= 0:
                        continue
                    mult = (
                        (widths or {}).get(name, 8)
                        if agg_kind == "slot_weighted"
                        else 1.0
                    )
                    values.append((w * cpi * mult, val))
            else:
                values = [
                    (w, traces[name][key])
                    for name, w in norm_present.items()
                    if traces[name][key] is not None
                    and (key != "ipc" or traces[name][key] > 0)
                ]
            if not values:
                row[key] = None
            elif agg_kind == "sum":
                row[key] = sum_present(*(value for _, value in values))
            elif agg_kind == "harmonic_ipc":
                row[key] = ratio(
                    sum(w for w, _ in values),
                    sum(w / value for w, value in values),
                )
            else:
                total = sum(w for w, _ in values)
                row[key] = (
                    finite(sum(w / total * value for w, value in values))
                    if total and math.isfinite(total)
                    else None
                )
        result[workload] = row
    return result


def describe_rows(rows):
    overall = {}
    for key, agg_kind in METRIC_AGG.items():
        values = [row[key] for row in rows if row[key] is not None]
        if agg_kind == "sum":
            overall[key] = sum_present(*values) if values else None
        else:
            try:
                overall[key] = statistics.fmean(values) if values else None
            except OverflowError:
                overall[key] = finite(
                    sum(value / len(values) for value in values)
                )
        if key == "ipc":
            overall["ipc_arith"] = overall[key]
            positive = [value for value in values if value > 0]
            overall[key] = (
                statistics.geometric_mean(positive) if positive else None
            )
    return overall


def compute_ci_score(traces, weights):
    """Compute legacy score.txt Overall IPC and Commit Branch MPKI."""
    if not traces:
        return None
    if weights is None:
        groups = [dict.fromkeys(traces, 1.0)]
        formula = "equal_trace_arith_mean"
    else:
        groups = [
            {n: w for n, w in points.items() if n in traces}
            for points in weights.values()
        ]
        groups = [pts for pts in groups if pts]
        formula = "equal_workload_slice_weighted_arith_mean"
    if not groups:
        return None
    slice_weights = {}
    for pts in groups:
        group_total = sum(pts.values())
        if not group_total or not math.isfinite(group_total):
            return None
        denom = group_total * len(groups)
        for name, weight in pts.items():
            slice_weights[name] = (
                weight / denom
                if math.isfinite(denom)
                else (weight / group_total) / len(groups)
            )
    if traces.keys() - slice_weights.keys():
        return None
    ipc_vals = [(slice_weights[n], traces[n].get("ipc")) for n in traces]
    br_vals = [
        (slice_weights[n], traces[n].get("commit_branch_mpki")) for n in traces
    ]
    ipc = (
        finite(sum(w * v for w, v in ipc_vals))
        if all(v is not None for _, v in ipc_vals)
        else None
    )
    branch_mpki = (
        finite(sum(w * v for w, v in br_vals))
        if all(v is not None for _, v in br_vals)
        else None
    )
    return {
        "ipc": ipc,
        "branch_mpki": branch_mpki,
        "ipc_formula": formula,
        "branch_counter": CPU + "commit.branchMispredicts",
    }


def export_archive_summary(
    archive_dir: Path,
    benchmark_type: str = "",
    weights_path: Path | None = None,
) -> dict:
    """Parse a trace archive and build a sanitized public CI summary."""
    archive_dir = Path(archive_dir).resolve()
    metadata = parse_metadata(archive_dir)
    benchmark_type = benchmark_type or metadata.get("benchmark_type", "")
    (
        manifest_hash,
        expected,
        samples,
        notes,
        windows_by_trace,
    ) = _parse_checkpoints_file(archive_dir)
    ov_warmup, ov_maxinsts, ov_maxinsts_set = extra_args_window_overrides(
        metadata.get("extra_args", "")
    )
    candidates, root, mtime = trace_candidates(archive_dir)
    expected_set = set(expected) if manifest_hash is not None else None
    unexpected = (
        sorted(name for name in candidates if name not in expected_set)
        if expected_set is not None
        else []
    )
    scoped_candidates = (
        [name for name in candidates if name in expected_set]
        if expected_set is not None
        else candidates
    )
    weights_path = find_weights(archive_dir, benchmark_type, weights_path)
    weights = read_weights(weights_path.read_bytes()) if weights_path else None
    weighted_names = (
        {name for points in weights.values() for name in points}
        if weights is not None
        else None
    )
    slice_to_weight = (
        {
            name: (wl, w)
            for wl, pts in weights.items()
            for name, w in pts.items()
        }
        if weights is not None
        else {}
    )
    traces, failed, widths = {}, {}, {}
    effective_windows = []
    for name in scoped_candidates:
        path = safe_stats_path(archive_dir, root, name)
        if path is None:
            failed[name] = "unsafe stats path"
            continue
        if mtime is None:
            if (path.parent / "abort").exists():
                failed[name] = "abort marker"
                continue
            if (path.parent / "running").exists():
                failed[name] = "run in progress"
                continue
        width, cfg_warmup, cfg_maxinsts = read_cpu_config(path, archive_dir)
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
        effective_windows.append((exp_warmup, exp_sample))
        try:
            row = verify_trace_stats_file(
                path,
                issue_width=width,
                exp_warmup=exp_warmup,
                exp_sample=exp_sample,
            )
            if weighted_names is not None and name not in weighted_names:
                raise ValueError("missing SimPoint weight")
        except (OSError, ValueError) as error:
            failed[name] = _sanitize_failure_reason(error)
        else:
            row["expected_warmup_insts"] = exp_warmup
            row["expected_sample_insts"] = exp_sample
            row["roi_coverage_ratio"] = (
                ratio(row["sim_insts"], exp_sample) if exp_sample else None
            )
            row["roi_shortfall_insts"] = (
                max(0, int(round(exp_sample - row["sim_insts"])))
                if exp_sample
                else None
            )
            if name in slice_to_weight:
                wl, w = slice_to_weight[name]
                row["workload"] = wl
                row["rv64_weight"] = w
            row["verified"] = bool(
                mtime is not None or (path.parent / "completed").exists()
            )
            traces[name] = row
            widths[name] = width

    expected = expected if manifest_hash is not None else candidates
    for name in expected:
        if name not in traces:
            if name not in failed:
                p = safe_stats_path(archive_dir, root, name)
                if p is not None and mtime is None:
                    if (p.parent / "running").exists():
                        failed[name] = "run in progress"
                        continue
                    if (p.parent / "abort").exists():
                        failed[name] = "abort marker"
                        continue
            failed.setdefault(name, "not in scorable traces")
    coverage = re.search(r"(\d+)\s*/\s*(\d+)", metadata.get("coverage", ""))
    expected_count = len(expected)
    if coverage and manifest_hash is None:
        expected_count = max(expected_count, int(coverage[2]))

    if not effective_windows and windows_by_trace:
        effective_windows = list(windows_by_trace.values())

    categories = {}
    if weights is None:
        workloads = traces
        slices = None
        for name, row in workloads.items():
            prefix = name.split("_", 1)[0]
            categories.setdefault(prefix, []).append(row)
        categories = {
            prefix: describe_rows(rows)
            for prefix, rows in sorted(categories.items())
        }
        agg_mode = "unweighted"
    else:
        workloads = weighted_workloads(traces, weights, widths=widths)
        slices = traces
        agg_mode = "weighted"

    overall = describe_rows(list(workloads.values()))
    public_run = {
        key: metadata[key] for key in PUBLIC_METADATA_KEYS if key in metadata
    }
    summary = {
        "schema_version": SUMMARY_SCHEMA_VERSION,
        "benchmark_type": benchmark_type,
        "archive_name": archive_dir.name,
        "aggregation_mode": agg_mode,
        "complete": (
            bool(traces) and len(traces) == expected_count and not failed
        ),
        "verified_source": (
            bool(traces) and all(r.get("verified") for r in traces.values())
        ),
        "scorable_count": len(traces),
        "expected_count": expected_count,
        "expected_traces": expected,
        "unexpected_traces": unexpected,
        "failed_traces": failed,
        "run": public_run,
        "manifest": {
            "sha256": manifest_hash,
            "notes": notes,
            "window_stats": _summarize_windows(effective_windows),
        },
        "ci_score": compute_ci_score(traces, weights),
        "metric_definitions": {
            "overall_ipc": "geometric_mean_across_workloads",
            "overall_ipc_arith": "arithmetic_mean_across_workloads",
            "workload_ipc": (
                "weighted_harmonic_mean_across_slices"
                if weights is not None
                else "trace_roi_ipc"
            ),
            "branch_mpki": MPKI["branch_mpki"],
            "commit_branch_mpki": MPKI["commit_branch_mpki"],
        },
        "overall": overall,
        "categories": categories,
        "workloads": workloads,
    }
    if slices is not None:
        summary["slices"] = slices
    return summary


def write_bytes_atomic(path: Path, payload: bytes):
    """Publish bytes atomically while respecting umask and rejecting symlinks."""
    path.parent.mkdir(parents=True, exist_ok=True)
    existing_mode = None
    try:
        info = path.lstat()
    except FileNotFoundError:
        info = None
    if info is not None:
        if stat.S_ISLNK(info.st_mode):
            raise ValueError(f"refusing to write through symlink: {path}")
        if stat.S_ISREG(info.st_mode):
            existing_mode = stat.S_IMODE(info.st_mode)
    tmp_name = f".{path.name}.{os.getpid()}.{secrets.token_hex(6)}.tmp"
    temporary = path.parent / tmp_name
    fd = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o666)
    try:
        with os.fdopen(fd, "wb") as stream:
            stream.write(payload)
        if existing_mode is not None:
            os.chmod(temporary, existing_mode)
        os.replace(temporary, path)
    finally:
        temporary.unlink(missing_ok=True)


def write_json_atomic(path: Path, data: dict):
    """Publish JSON in a single rename after the write succeeds."""
    payload = json.dumps(data, allow_nan=False, indent=2) + "\n"
    write_bytes_atomic(path, payload.encode("utf-8"))


def _valid_metric_number(value):
    if value is None:
        return True
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return False
    try:
        return math.isfinite(value)
    except OverflowError:
        return False


def validate_public_summary(
    data: object,
    *,
    require_scorable: bool = False,
    require_complete: bool = False,
) -> None:
    """Validate an exported public metrics_summary.json payload."""
    if not isinstance(data, dict):
        raise ValueError("summary must be a JSON object")
    version = data.get("schema_version")
    if isinstance(version, bool) or version != SUMMARY_SCHEMA_VERSION:
        raise ValueError(f"unexpected schema_version: {version!r}")
    mode = data.get("aggregation_mode")
    if mode not in ("weighted", "unweighted"):
        raise ValueError("invalid aggregation_mode")
    if not isinstance(data.get("complete"), bool):
        raise ValueError("complete must be boolean")
    scorable = data.get("scorable_count")
    expected = data.get("expected_count")
    if (
        not isinstance(scorable, int)
        or isinstance(scorable, bool)
        or scorable < 0
        or not isinstance(expected, int)
        or isinstance(expected, bool)
        or expected < 0
    ):
        raise ValueError("invalid scorable_count or expected_count")
    for key in (
        "run",
        "manifest",
        "metric_definitions",
        "overall",
        "categories",
        "workloads",
    ):
        if not isinstance(data.get(key), dict):
            raise ValueError(f"missing or invalid object field: {key}")
    if mode == "weighted":
        slices = data.get("slices")
        if not isinstance(slices, dict):
            raise ValueError("weighted summary must include slices object")
        slice_workloads = set()
        for name, row in slices.items():
            if not isinstance(row, dict):
                raise ValueError(f"invalid slice row: {name}")
            workload_name = row.get("workload")
            if not isinstance(workload_name, str) or not workload_name:
                raise ValueError(f"slice {name} missing workload identifier")
            slice_workloads.add(workload_name)
            for key in METRIC_AGG:
                if key not in row or not _valid_metric_number(row[key]):
                    raise ValueError(f"invalid metric {key} on slice {name}")
        if set(data["workloads"]) != slice_workloads:
            raise ValueError("weighted workloads keys do not match slices")
        scored_rows = slices
    else:
        if "slices" in data:
            raise ValueError("unweighted summary must not duplicate slices")
        scored_rows = data["workloads"]
    if len(scored_rows) != scorable:
        raise ValueError("scorable_count does not match exported rows")
    expected_traces = data.get("expected_traces")
    if expected_traces is not None and (
        not isinstance(expected_traces, list)
        or not all(isinstance(name, str) for name in expected_traces)
    ):
        raise ValueError("expected_traces must be a list of trace names")
    ci_score = data.get("ci_score")
    if ci_score is not None:
        if not isinstance(ci_score, dict):
            raise ValueError("ci_score must be an object or null")
        for key in ("ipc", "branch_mpki"):
            if key not in ci_score or not _valid_metric_number(ci_score[key]):
                raise ValueError(f"invalid ci_score metric: {key}")
    if data["complete"] and (
        scorable <= 0
        or not data["workloads"]
        or scorable != expected
        or data.get("failed_traces")
        or not isinstance(expected_traces, list)
        or len(expected_traces) != expected
        or set(scored_rows) != set(expected_traces)
    ):
        raise ValueError("complete summary must have non-empty full workloads")
    if require_complete and (
        not data["complete"]
        or scorable != expected
        or data.get("failed_traces")
        or data.get("unexpected_traces")
        or not isinstance(expected_traces, list)
        or len(expected_traces) != expected
        or set(scored_rows) != set(expected_traces)
    ):
        raise ValueError("summary is incomplete or has failed traces")
    if require_scorable or require_complete:
        if (
            scorable <= 0
            or not data["workloads"]
            or data["overall"].get("ipc") is None
        ):
            raise ValueError("summary has no scorable workloads")
        if (
            not isinstance(ci_score, dict)
            or ci_score.get("ipc") is None
            or ci_score.get("branch_mpki") is None
        ):
            raise ValueError(
                "summary missing finite ci_score ipc or branch_mpki"
            )
    for key in (*METRIC_AGG, "ipc_arith"):
        if key not in data["overall"] or not _valid_metric_number(
            data["overall"][key]
        ):
            raise ValueError(f"invalid overall metric: {key}")
    for name, row in data["categories"].items():
        if not isinstance(row, dict):
            raise ValueError(f"invalid category row: {name}")
        for key in (*METRIC_AGG, "ipc_arith"):
            if key not in row or not _valid_metric_number(row[key]):
                raise ValueError(f"invalid metric {key} on category {name}")
    for name, row in data["workloads"].items():
        if not isinstance(row, dict):
            raise ValueError(f"invalid workload row: {name}")
        for key in METRIC_AGG:
            if key not in row or not _valid_metric_number(row[key]):
                raise ValueError(f"invalid metric {key} on workload {name}")


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--validate-summary",
        type=Path,
        required=True,
        help="Validate an exported metrics_summary.json file",
    )
    parser.add_argument(
        "--require-scorable",
        action="store_true",
        help="Fail when no scorable workloads or overall IPC are present",
    )
    parser.add_argument(
        "--require-complete",
        action="store_true",
        help="Fail unless all expected traces passed ROI verification",
    )
    args = parser.parse_args(argv)
    try:
        payload = json.loads(args.validate_summary.read_text(encoding="utf-8"))
        validate_public_summary(
            payload,
            require_scorable=args.require_scorable,
            require_complete=args.require_complete,
        )
    except (OSError, ValueError) as error:
        print(
            f"Invalid trace summary {args.validate_summary}: {error}",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
