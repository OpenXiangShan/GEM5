"""Extract ROI metrics and aggregate verified XS-GEM5 trace archives."""

from dataclasses import dataclass
import hashlib
import json
import math
import os
from pathlib import Path
import re
import secrets
import stat
import statistics

from .benchmarks import resolve_benchmark

SUMMARY_SCHEMA_VERSION = 3
MIN_ROI_COVERAGE_RATIO = 0.99
METRIC_GROUPS = (
    "overview", "bpu_frontend", "cache", "topdown", "trace_health",
)

CPU = "system.cpu."
BP = CPU + "branchPred."
FETCH = CPU + "fetch."
L2_DIRECT = re.compile(
    r"system\.l2\.demand(Misses|Hits|Accesses)::(.+)"
)
L2_SLICES_ALL = re.compile(
    r"(system\.l2_wrappers\.slices\d+\.inner_cache)\."
    r"demand(Misses|Hits|Accesses)::(.+)"
)
L2_SLICES = re.compile(
    r"system\.l2_wrappers\.slices\d+\.inner_cache\.demandMisses::"
    r"(cpu\.inst|cpu\.data|total)"
)

# The direct metrics map to one counter, optionally divided by a denominator.
MPKI = {
    "branch_mpki": (BP + "branchClassCountsTotal", "Branch MPKI"),
    "commit_branch_mpki": (CPU + "commit.branchMispredicts", "Commit MPKI"),
    "cond_mpki": (BP + "branchClassMisses::cond_branch", "Conditional MPKI"),
    "indirect_jump_mpki": (
        BP + "branchClassMisses::indirect_jump",
        "Indirect Jump MPKI",
    ),
    "indirect_call_mpki": (
        BP + "branchClassMisses::indirect_call",
        "Indirect Call MPKI",
    ),
    "return_mpki": (BP + "branchClassMisses::return", "Return MPKI"),
    "s3_wrong_mbtb_mpki": (BP + "s3PredWrongMbtb", "S3 Wrong mBTB MPKI"),
    "s3_wrong_tage_mpki": (BP + "s3PredWrongTage", "S3 Wrong TAGE MPKI"),
    "s3_wrong_ittage_mpki": (BP + "s3PredWrongIttage", "S3 Wrong ITTAGE MPKI"),
    "s3_wrong_ras_mpki": (BP + "s3PredWrongRas", "S3 Wrong RAS MPKI"),
    "s1_wrong_abtb_mpki": (BP + "s1PredWrongAbtb", "S1 Wrong aBTB MPKI"),
    "s1_wrong_ubtb_mpki": (BP + "s1PredWrongUbtb", "S1 Wrong uBTB MPKI"),
    "s1_wrong_ft_mpki": (
        BP + "s1PredWrongFallthrough",
        "S1 Wrong Fallthrough MPKI",
    ),
    "mbtb_taken_miss_mpki": (
        BP + "mbtb.allBranchMissTakens",
        "mBTB Taken-Miss MPKI",
    ),
    "abtb_taken_miss_mpki": (
        BP + "abtb.allBranchMissTakens",
        "aBTB Taken-Miss MPKI",
    ),
    "override_mpki": (BP + "overrideCount", "Override MPKI"),
    "override_bubble_mpki": (BP + "overrideBubbleNum", "Override Bubble MPKI"),
}
CACHE_MPKI = {
    "l1i_mpki": (CPU + "icache.demandMisses::total", "L1I MPKI"),
    "l1d_mpki": (CPU + "dcache.demandMisses::total", "L1D MPKI"),
    "l2_inst_mpki": ("system.l2.demandMisses::cpu.inst", "L2-Inst MPKI"),
    "l2_data_mpki": ("system.l2.demandMisses::cpu.data", "L2-Data MPKI"),
    "l2_total_mpki": ("system.l2.demandMisses::total", "L2 Total MPKI"),
    "l3_mpki": ("system.l3.demandMisses::total", "L3 MPKI"),
}
HEALTH_MPKI = {
    "ctrl_squash_decode_mpki": (
        BP + "controlSquashFromDecode",
        "Decode Control Squash MPKI",
    ),
    "ctrl_squash_commit_mpki": (
        BP + "controlSquashFromCommit",
        "Commit Control Squash MPKI",
    ),
    "non_ctrl_squash_mpki": (
        BP + "nonControlSquash", "Non-Control Squash MPKI",
    ),
    "trap_squash_mpki": (BP + "trapSquash", "Trap Squash MPKI"),
}
RATIOS = {
    "icache_stall_ratio": (FETCH + "icacheStallCycles", "I-Cache Stall Ratio"),
    "ftq_not_valid_ratio": (BP + "ftqNotValid", "FTQ Invalid Ratio"),
    "fsq_hungry_ratio": (BP + "fsqFullFetchHungry", "FSQ Hungry Ratio"),
}
HEALTH_COUNTS = {
    "trace_meta_cleanup_calls": (
        FETCH + "traceMetaCleanupSquashCalls",
        "Trace Metadata Cleanup Calls",
    ),
    "trace_meta_cleanup_entries": (
        FETCH + "traceMetaCleanupSquashEntries",
        "Trace Metadata Cleanup Entries",
    ),
    "mixed_encoding_pc": (
        CPU + "traceReader.stats.mixedEncodingPc", "Mixed PC",
    ),
    "buffer_underruns": (
        CPU + "traceReader.stats.bufferUnderruns",
        "Trace Buffer Underruns",
    ),
}


@dataclass(frozen=True)
class MetricSpec:
    key: str
    label: str
    unit: str
    group: str
    higher_is_better: bool
    fmt: str = ".6f"
    agg_kind: str = "mean"


def metric_specs():
    """Describe metrics in display order."""
    yield MetricSpec(
        "ipc", "IPC", "insts/cycle", "overview", True, ".6f", "harmonic_ipc"
    )
    yield MetricSpec("cpi", "CPI", "cycles/inst", "overview", False)
    yield MetricSpec(
        "sim_insts", "Simulated Instructions", "insts", "overview", True,
        ".0f", "sum",
    )
    yield MetricSpec(
        "num_cycles", "Cycles", "cycles", "overview", False, ".0f", "sum"
    )
    for key, label in (
        ("roi_host_seconds", "ROI Host Time"),
        ("total_host_seconds", "Total Host Time"),
    ):
        yield MetricSpec(key, label, "s", "overview", False, ".2f", "sum")
    yield MetricSpec(
        "host_kips", "Simulation Speed (Host KIPS)", "KIPS", "overview", True,
        ".2f",
    )
    for key, (_, label) in MPKI.items():
        yield MetricSpec(key, label, "MPKI", "bpu_frontend", False)
    yield MetricSpec(
        "fetch_nisn_mean", "Mean Fetch Instructions", "insts",
        "bpu_frontend", True,
    )
    for key, (_, label) in RATIOS.items():
        yield MetricSpec(
            key, label, "ratio", "bpu_frontend", False, ".6f",
            "cycle_weighted",
        )
    for key, (_, label) in CACHE_MPKI.items():
        yield MetricSpec(key, label, "MPKI", "cache", False)
    for suffix, label in (
        ("retiring", "Retiring"),
        ("frontend", "Frontend Bound"),
        ("frontend_latency", "Frontend Latency"),
        ("bad_spec", "Bad Speculation"),
        ("backend", "Backend Bound"),
        ("core_bound", "Core Bound"),
        ("mem_bound", "Memory Bound"),
    ):
        kind = (
            "cycle_weighted"
            if suffix == "frontend_latency"
            else "slot_weighted"
        )
        yield MetricSpec(
            "td_" + suffix, label, "ratio", "topdown", suffix == "retiring",
            ".6f", kind,
        )
    for key, (_, label) in HEALTH_MPKI.items():
        yield MetricSpec(key, label, "MPKI", "trace_health", False)
    for key, (_, label) in HEALTH_COUNTS.items():
        yield MetricSpec(
            key, label, "count", "trace_health", False, ".0f", "sum"
        )


METRIC_SPECS = {spec.key: spec for spec in metric_specs()}
DIRECT_MPKI = MPKI | CACHE_MPKI | HEALTH_MPKI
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
COUNTERS = (
    {
        name for name, _ in
        (DIRECT_MPKI | RATIOS | HEALTH_COUNTS).values()
    }
    | set(TOPDOWN_COUNTERS.values())
    | set(TOPDOWN_NATIVE.values())
    | CACHE_ACCESS_COUNTERS
    | {
        "simInsts",
        "simTicks",
        "finalTick",
        CPU + "numCycles",
        "hostSeconds",
        FETCH + "nisnDist::mean",
    }
)


def finite(value):
    return value if math.isfinite(value) else None


def ratio(numerator, denominator, scale=1.0):
    if (
        numerator is None or not denominator
        or not math.isfinite(denominator)
    ):
        return None
    return finite(numerator / denominator * scale)


def sum_present(*values):
    if any(value is None for value in values):
        return None
    return finite(sum(values))


def negate(value):
    return None if value is None else -value


def read_decode_width(stats_file: Path, root_dir: Path | None = None) -> int:
    """Read [system.cpu] decodeWidth from sibling config.ini (default 8)."""
    cfg = stats_file.parent / "config.ini"
    base = root_dir.resolve() if root_dir is not None else stats_file.parent
    try:
        if not cfg.is_file() or not cfg.resolve().is_relative_to(base):
            return 8
    except OSError:
        return 8
    in_cpu = False
    try:
        for raw in cfg.read_text(encoding="utf-8", errors="replace").splitlines():
            line = raw.strip()
            if not line or line.startswith(("#", ";")):
                continue
            if line.startswith("[") and line.endswith("]"):
                in_cpu = line == "[system.cpu]"
                continue
            if in_cpu and line.startswith("decodeWidth="):
                try:
                    width = int(line.split("=", 1)[1].strip())
                    if width > 0:
                        return width
                except ValueError:
                    return 8
    except OSError:
        return 8
    return 8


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
        "td_retiring", "td_frontend", "td_frontend_latency",
        "td_bad_spec", "td_backend",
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
            td_backend is None or part is None
            or raw_total is None or raw_total <= 0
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
        acc is not None and hits is not None and acc >= 0 and hits >= 0
        and math.isclose(acc, hits, rel_tol=0.0, abs_tol=1e-9)
    ):
        return 0.0
    if req != "total" and f"{prefix}.demandAccesses::{req}" not in stats:
        tot_acc = stats.get(f"{prefix}.demandAccesses::total")
        tot_hit = stats.get(f"{prefix}.demandHits::total")
        if (
            tot_acc is not None and tot_hit is not None
            and tot_acc >= 0 and tot_hit >= 0
            and math.isclose(tot_acc, tot_hit, rel_tol=0.0, abs_tol=1e-9)
        ):
            return 0.0
        tot_miss = stats.get(f"{prefix}.demandMisses::total")
        if tot_miss is not None and tot_miss >= 0:
            sub_prefix = f"{prefix}.demandMisses::"
            others = [
                v for k, v in stats.items()
                if k.startswith(sub_prefix) and k != f"{sub_prefix}total"
            ]
            if (
                all(v is not None and v >= 0 for v in others)
                and math.isclose(
                    sum(others), tot_miss, rel_tol=0.0, abs_tol=1e-9
                )
            ):
                return 0.0
    return None


def compute_total_host_seconds(blocks):
    """Sum hostSeconds across distinct reset intervals without double-count."""
    times = [block.get("hostSeconds") for block in blocks]
    if any(value is None for value in times):
        return None
    has_ticks = [
        block.get("finalTick") is not None and block.get("simTicks") is not None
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
    if len(blocks) == 1 or not any(has_ticks):
        return sum_present(*times)
    return None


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


def parse_trace_stats_file(path: Path, issue_width: int | None = None) -> dict:
    """Read the final complete dump as ROI and sum host time over resets."""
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
        issue_width = read_decode_width(path)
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
    slice_prefixes = sorted({
        match[1] for name in stats if (match := L2_SLICES_ALL.fullmatch(name))
    })
    if slice_prefixes:
        for suffix in ("cpu.inst", "cpu.data", "total"):
            resolved = [
                resolve_cache_misses(stats, pfx, suffix)
                for pfx in slice_prefixes
            ]
            stats["system.l2.demandMisses::" + suffix] = sum_present(*resolved)
    else:
        for suffix in ("cpu.inst", "cpu.data", "total"):
            miss_key = "system.l2.demandMisses::" + suffix
            if miss_key not in stats:
                resolved = resolve_cache_misses(stats, "system.l2", suffix)
                if resolved is not None:
                    stats[miss_key] = resolved
    metrics.update({
        key: ratio(stats.get(name), insts, 1000)
        for key, (name, _) in DIRECT_MPKI.items()
    })
    metrics.update({
        key: ratio(stats.get(name), cycles)
        for key, (name, _) in RATIOS.items()
    })
    metrics.update({
        key: stats.get(name) for key, (name, _) in HEALTH_COUNTS.items()
    })
    metrics.update(topdown_metrics(stats, insts, cycles, issue_width))
    return metrics


def within_dir(path: Path, base: Path) -> bool:
    try:
        return path.resolve().is_relative_to(base.resolve())
    except OSError:
        return False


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


def _parse_checkpoints_file(archive_dir: Path):
    """Parse checkpoints.lst into (hash, names, expected, notes, windows)."""
    path = archive_dir / "checkpoints.lst"
    if not path.is_file() or not within_dir(path, archive_dir):
        return None, [], {}, [], None, {}
    data = path.read_bytes()
    names = {}
    expected = {}
    notes = []
    windows = []
    windows_by_trace = {}
    for line in data.decode("utf-8").splitlines():
        line = line.strip()
        if line.startswith("#"):
            note = line.removeprefix("#").strip()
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
            expected[name] = sample
            windows_by_trace[name] = (warmup, sample)
            windows.append((warmup, sample, warmup + sample))
    window_stats = {
        f"{bound.__name__}_{key}": bound(values)
        for key, values in zip(("warmup", "sample", "total"), zip(*windows))
        for bound in (min, max)
    }
    return (
        hashlib.sha256(data).hexdigest(), list(names), expected, notes,
        window_stats or None, windows_by_trace,
    )


def read_checkpoints_manifest(
    archive_dir: Path,
) -> tuple[
    str | None, list[str], dict[str, int], list[str], dict[str, int] | None
]:
    """Read selected traces, requested ROI lengths, and window policy."""
    return _parse_checkpoints_file(archive_dir)[:5]


def read_checkpoints_windows(archive_dir: Path) -> dict[str, tuple[int, int]]:
    """Return {trace_name: (warmup_insts, sample_insts)} from manifest."""
    return _parse_checkpoints_file(archive_dir)[5]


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
    nested = sorted(
        path for path in root.glob("*/stats.txt")
        if not path.parent.is_symlink()
    ) if not root.is_symlink() and within_dir(root, archive_dir) else []
    direct = sorted(
        path for path in archive_dir.glob("*/stats.txt")
        if path.parent != root and not path.parent.is_symlink()
    )
    if not nested and (direct or not root.is_dir()):
        root = archive_dir
    mtime = passed_mtime(archive_dir)
    if mtime is not None:
        lines = (archive_dir / "passed.lst").read_text(
            encoding="utf-8"
        ).splitlines()
        names = dict.fromkeys(line.strip() for line in lines)
        return [name for name in names if valid_trace_name(name)], root, mtime
    names = dict.fromkeys(path.parent.name for path in nested + direct)
    return list(names), root, None


def discover_passed_traces(
    archive_dir: Path,
) -> tuple[list[str], Path, int | None]:
    """Use the verified pass list or discover usable ad-hoc ROI dumps."""
    candidates, root, mtime = trace_candidates(archive_dir)
    names = []
    for name in candidates:
        path = safe_stats_path(archive_dir, root, name)
        if path is None:
            continue
        if mtime is not None:
            if path.is_file():
                names.append(name)
        elif (
            not (path.parent / "abort").exists()
            and not (path.parent / "running").exists()
        ):
            try:
                parse_trace_stats_file(path)
            except (OSError, ValueError):
                continue
            names.append(name)
    return names, root, mtime


def find_weights(archive_dir, benchmark_type, weights_path):
    archived = archive_dir / "cluster.json"
    if weights_path is not None:
        return Path(weights_path)
    if archived.is_file() and within_dir(archived, archive_dir):
        return archived
    try:
        path = resolve_benchmark(benchmark_type).weights
    except (KeyError, ValueError):
        return None
    return path if path and path.is_file() else None


def read_weights(data):
    """Read SimPoint weights by workload and validate slice membership."""
    weights = {}
    seen = set()
    workloads = json.loads(data)["workloads"]
    for workload, points in workloads.items():
        weights[workload] = {}
        for name, point in points.items():
            weight = float(point["rv64_weight"])
            if not math.isfinite(weight) or weight <= 0 or name in seen:
                raise ValueError(f"invalid or duplicate trace weight: {name}")
            seen.add(name)
            weights[workload][name] = weight
    return weights


def weighted_workloads(traces, weights, widths=None):
    result = {}
    for workload, points in weights.items():
        present = {name: w for name, w in points.items() if name in traces}
        if not present:
            continue
        row = {
            "weight_coverage": ratio(
                sum(present.values()), sum(points.values())
            ),
        }
        for key, spec in METRIC_SPECS.items():
            if spec.agg_kind in ("cycle_weighted", "slot_weighted"):
                values = []
                for name, w in present.items():
                    val = traces[name][key]
                    cpi = traces[name].get("cpi")
                    if val is None or cpi is None or cpi <= 0:
                        continue
                    mult = (
                        (widths or {}).get(name, 8)
                        if spec.agg_kind == "slot_weighted" else 1.0
                    )
                    values.append((w * cpi * mult, val))
            else:
                values = [
                    (w, traces[name][key]) for name, w in present.items()
                    if traces[name][key] is not None
                    and (key != "ipc" or traces[name][key] > 0)
                ]
            if not values:
                row[key] = None
            elif spec.agg_kind == "sum":
                row[key] = sum_present(*(value for _, value in values))
            elif spec.agg_kind == "harmonic_ipc":
                row[key] = ratio(
                    sum(w for w, _ in values),
                    sum(w / value for w, value in values),
                )
            else:
                total = sum(w for w, _ in values)
                row[key] = (
                    finite(sum(w / total * value for w, value in values))
                    if total and math.isfinite(total) else None
                )
        result[workload] = row
    return result


def percentile90(values):
    """Calculate the 90th percentile by linear interpolation."""
    ordered = sorted(values)
    index = (len(ordered) - 1) * 0.9
    start = int(index)
    return ordered[start] + (index - start) * (
        ordered[math.ceil(index)] - ordered[start]
    )


def describe_rows(rows):
    overall, medians, upper = {}, {}, {}
    for key, spec in METRIC_SPECS.items():
        values = [row[key] for row in rows if row[key] is not None]
        if spec.agg_kind == "sum":
            overall[key] = sum_present(*values) if values else None
        else:
            try:
                overall[key] = statistics.fmean(values) if values else None
            except OverflowError:
                overall[key] = finite(
                    sum(value / len(values) for value in values)
                )
        medians[key] = finite(statistics.median(values)) if values else None
        upper[key] = finite(percentile90(values)) if values else None
        if key == "ipc":
            overall["ipc_arith"] = overall[key]
            positive = [value for value in values if value > 0]
            overall[key] = (
                statistics.geometric_mean(positive) if positive else None
            )
    return overall, medians, upper


def aggregate_traces(summary, traces, weights):
    """Aggregate the metrics already extracted from the chosen slices."""
    categories = {}
    widths = summary.get("trace_widths")
    if weights is None:
        workloads = traces
        for name, row in workloads.items():
            prefix = name.split("_", 1)[0]
            categories.setdefault(prefix, []).append(row)
        categories = {
            prefix: describe_rows(rows)[0]
            for prefix, rows in sorted(categories.items())
        }
    else:
        workloads = weighted_workloads(traces, weights, widths=widths)
    overall, medians, upper = describe_rows(list(workloads.values()))
    return summary | {
        "aggregation_mode": (
            "weighted" if weights is not None else "unweighted"
        ),
        "traces": traces,
        "workloads": workloads,
        "categories": categories,
        "overall": overall,
        "overall_median": medians,
        "overall_p90": upper,
    }


def filter_summary(
    summary, allowed_traces, benchmark_type="", weights_path=None
):
    """Re-aggregate a full summary for a selected set of traces."""
    weights = summary.get("weights")
    if "weights" not in summary:
        suite = benchmark_type or summary["metadata"].get("benchmark_type", "")
        path = find_weights(Path(summary["archive_dir"]), suite, weights_path)
        weights = read_weights(path.read_bytes()) if path else None
    traces = {
        name: row for name, row in summary["traces"].items()
        if name in allowed_traces
    }
    expected = [
        name for name in summary["expected_traces"] if name in allowed_traces
    ]
    failed = {
        name: reason for name, reason in summary["failed_traces"].items()
        if name in allowed_traces
    }
    widths = summary.get("trace_widths")
    if isinstance(widths, dict):
        widths = {
            name: w for name, w in widths.items() if name in allowed_traces
        }
    subset = summary | {
        "expected_traces": expected,
        "scorable_count": len(traces),
        "expected_count": len(expected),
        "complete": (
            bool(traces) and set(expected) <= traces.keys() and not failed
        ),
        "failed_traces": failed,
        "trace_widths": widths,
        "verified_source": (
            bool(traces)
            and all(bool(row.get("verified")) for row in traces.values())
        ),
    }
    return aggregate_traces(subset, traces, weights)


def aggregate_archive(
    archive_dir: Path,
    benchmark_type: str = "",
    weights_path: Path | None = None,
    allowed_traces: set[str] | None = None,
) -> dict:
    """Parse a trace archive and measure coverage against its selection."""
    archive_dir = Path(archive_dir).resolve()
    metadata = parse_metadata(archive_dir)
    benchmark_type = benchmark_type or metadata.get("benchmark_type", "")
    manifest_hash, expected, samples, notes, windows = (
        read_checkpoints_manifest(archive_dir)
    )
    windows_by_trace = read_checkpoints_windows(archive_dir)
    candidates, root, mtime = trace_candidates(archive_dir)
    expected_set = set(expected) if manifest_hash is not None else None
    unexpected = (
        sorted(name for name in candidates if name not in expected_set)
        if expected_set is not None else []
    )
    scoped_candidates = (
        [name for name in candidates if name in expected_set]
        if expected_set is not None else candidates
    )
    weights_path = find_weights(archive_dir, benchmark_type, weights_path)
    weights = read_weights(weights_path.read_bytes()) if weights_path else None
    weighted_names = (
        {name for points in weights.values() for name in points}
        if weights is not None else None
    )
    traces, failed, widths = {}, {}, {}
    for name in scoped_candidates:
        if allowed_traces is not None and name not in allowed_traces:
            continue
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
        try:
            width = read_decode_width(path, archive_dir)
            row = parse_trace_stats_file(path, issue_width=width)
            if weighted_names is not None and name not in weighted_names:
                raise ValueError("missing SimPoint weight")
            exp_warmup, exp_sample = windows_by_trace.get(name, (None, None))
            if (
                exp_warmup is not None and exp_warmup > 0
                and row["num_dumps"] < 2
            ):
                raise ValueError(
                    f"missing post-warmup ROI dump "
                    f"(warmup={exp_warmup}, dumps={row['num_dumps']})"
                )
            if exp_sample is not None and exp_sample > 0:
                cov = row["sim_insts"] / exp_sample
                if cov < MIN_ROI_COVERAGE_RATIO:
                    raise ValueError(
                        f"ROI ended early: {int(row['sim_insts'])}/"
                        f"{exp_sample} insts ({cov * 100:.2f}%)"
                    )
        except (OSError, ValueError) as error:
            failed[name] = str(error)
        else:
            exp_warmup, exp_sample = windows_by_trace.get(name, (None, None))
            if exp_sample is None:
                exp_sample = samples.get(name)
            row["expected_warmup_insts"] = exp_warmup
            row["expected_sample_insts"] = exp_sample
            row["roi_coverage_ratio"] = (
                ratio(row["sim_insts"], exp_sample) if exp_sample else None
            )
            row["roi_shortfall_insts"] = (
                max(0, int(round(exp_sample - row["sim_insts"])))
                if exp_sample else None
            )
            row["verified"] = bool(
                mtime is not None or (path.parent / "completed").exists()
            )
            traces[name] = row
            widths[name] = width
    expected = expected if manifest_hash is not None else candidates
    if allowed_traces is not None:
        expected = [name for name in expected if name in allowed_traces]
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
    if coverage and manifest_hash is None and allowed_traces is None:
        expected_count = max(expected_count, int(coverage[2]))
    summary = {
        "schema_version": SUMMARY_SCHEMA_VERSION,
        "archive_dir": str(archive_dir),
        "archive_name": archive_dir.name,
        "metadata": metadata,
        "manifest_sha256": manifest_hash,
        "manifest_notes": notes,
        "window_stats": windows,
        "passed_mtime_ns": mtime,
        "expected_traces": expected,
        "unexpected_traces": unexpected,
        "scorable_count": len(traces),
        "expected_count": expected_count,
        "complete": (
            bool(traces) and len(traces) == expected_count and not failed
        ),
        "verified_source": (
            bool(traces) and all(r.get("verified") for r in traces.values())
        ),
        "failed_traces": failed,
        "trace_widths": widths,
        "weights": weights,
    }
    return aggregate_traces(summary, traces, weights)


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


def write_text_atomic(path: Path, text: str):
    write_bytes_atomic(path, text.encode("utf-8"))


def write_json_atomic(path, data):
    """Publish JSON in a single rename after the write succeeds."""
    payload = json.dumps(data, allow_nan=False, indent=2) + "\n"
    write_text_atomic(path, payload)


def _valid_summary_payload(summary):
    if not isinstance(summary, dict):
        return False
    if summary.get("schema_version") != SUMMARY_SCHEMA_VERSION:
        return False
    if not isinstance(summary.get("complete"), bool):
        return False
    for key in ("scorable_count", "expected_count"):
        value = summary.get(key)
        if not isinstance(value, int) or isinstance(value, bool):
            return False
    if not isinstance(summary.get("expected_traces"), list):
        return False
    if summary.get("aggregation_mode") not in ("weighted", "unweighted"):
        return False
    for key in (
        "failed_traces", "metadata", "traces", "workloads",
        "categories", "overall", "overall_median", "overall_p90",
        "cache_signature",
    ):
        if not isinstance(summary.get(key), dict):
            return False
    for value in summary["overall"].values():
        if value is None:
            continue
        if (
            isinstance(value, bool)
            or not isinstance(value, (int, float))
            or not math.isfinite(value)
        ):
            return False
    return True


def read_summary(path):
    try:
        if path.is_symlink():
            return None
        summary = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    if _valid_summary_payload(summary):
        return summary
    return None


def cache_signature(archive_dir, benchmark_type, weights_path):
    archive_dir = Path(archive_dir).resolve()
    manifest_hash, expected, *_ = read_checkpoints_manifest(archive_dir)
    mtime = passed_mtime(archive_dir)
    weights = find_weights(archive_dir, benchmark_type, weights_path)
    meta_path = archive_dir / "metadata.txt"
    meta_sig = None
    if meta_path.is_file() and within_dir(meta_path, archive_dir):
        info = meta_path.stat()
        meta_sig = [info.st_mtime_ns, info.st_size]
    passed_sig = None
    passed_file = archive_dir / "passed.lst"
    if mtime is not None and passed_file.is_file():
        info = passed_file.stat()
        passed_sig = [
            info.st_mtime_ns,
            info.st_size,
            hashlib.sha256(passed_file.read_bytes()).hexdigest(),
        ]
    candidates, root, _ = trace_candidates(archive_dir)
    if manifest_hash is not None:
        expected_set = set(expected)
        scope = [name for name in candidates if name in expected_set]
        all_names = sorted(dict.fromkeys([*scope, *expected]))
    else:
        all_names = sorted(dict.fromkeys(candidates))
    trace_sigs = []
    for name in all_names:
        path = stats_path(archive_dir, root, name)
        if path.parent.is_symlink() or not within_dir(path, archive_dir):
            trace_sigs.append([name, "unsafe"])
            continue
        try:
            st = path.stat()
            stats_info = [st.st_mtime_ns, st.st_size]
        except OSError:
            stats_info = None
        cfg = path.parent / "config.ini"
        cfg_info = None
        if cfg.is_file() and within_dir(cfg, archive_dir):
            try:
                cst = cfg.stat()
                cfg_info = [cst.st_mtime_ns, cst.st_size]
            except OSError:
                cfg_info = None
        trace_sigs.append([
            name,
            str(path.relative_to(archive_dir)),
            stats_info,
            cfg_info,
            (path.parent / "abort").exists(),
            (path.parent / "running").exists(),
            (path.parent / "completed").exists(),
        ])
    return {
        "archive_dir": str(archive_dir),
        "metadata": meta_sig,
        "passed": passed_sig,
        "manifest_sha256": manifest_hash,
        "weights_sha256": (
            hashlib.sha256(weights.read_bytes()).hexdigest()
            if weights else None
        ),
        "trace_stats": trace_sigs,
    }


def load_or_parse_archive(
    archive_dir: Path,
    benchmark_type: str = "",
    weights_path: Path | None = None,
    cache_dir: Path | None = None,
    use_cache: bool = True,
    write_summary: bool = False,
    allowed_traces: set[str] | None = None,
) -> dict:
    """Load the full summary before any in-memory trace intersection."""
    archive_dir = Path(archive_dir).resolve()
    suite = (
        benchmark_type
        or parse_metadata(archive_dir).get("benchmark_type", "")
        or archive_dir.parent.name
    )
    signature = cache_signature(archive_dir, suite, weights_path)
    embedded = archive_dir / "metrics_summary.json"
    summary = None
    if use_cache and weights_path is None:
        candidate = read_summary(embedded)
        if candidate and candidate.get("cache_signature") == signature:
            summary = candidate
    cache = None
    if cache_dir is not None:
        if not valid_trace_name(suite):
            raise ValueError(f"invalid suite name: {suite!r}")
        cache = Path(cache_dir) / suite / f"{archive_dir.name}.json"
        if summary is None and use_cache:
            candidate = read_summary(cache)
            if candidate and candidate.get("cache_signature") == signature:
                summary = candidate
    if summary is None:
        sig_before = signature
        for attempt in range(2):
            if attempt:
                sig_before = cache_signature(archive_dir, suite, weights_path)
            candidate = aggregate_archive(archive_dir, suite, weights_path)
            sig_after = cache_signature(archive_dir, suite, weights_path)
            if sig_after == sig_before:
                candidate["cache_signature"] = sig_after
                summary = candidate
                break
        if summary is None:
            raise ValueError(f"archive modified while reading: {archive_dir}")
        if cache is not None:
            write_json_atomic(cache, summary)
    if allowed_traces is not None:
        return filter_summary(
            summary, allowed_traces, benchmark_type, weights_path
        )
    if write_summary:
        write_json_atomic(embedded, summary)
    return summary
