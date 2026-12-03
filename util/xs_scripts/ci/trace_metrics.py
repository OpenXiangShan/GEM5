"""Extract ROI metrics and aggregate verified XS-GEM5 trace archives."""

from dataclasses import dataclass
import hashlib
import json
import math
import os
from pathlib import Path
import re
import statistics
from tempfile import NamedTemporaryFile

from .benchmarks import resolve_benchmark

SUMMARY_SCHEMA_VERSION = 2
METRIC_GROUPS = (
    "overview", "bpu_frontend", "cache", "topdown", "trace_health",
)

CPU = "system.cpu."
BP = CPU + "branchPred."
FETCH = CPU + "fetch."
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
        yield MetricSpec(key, label, "ratio", "bpu_frontend", False)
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
        yield MetricSpec(
            "td_" + suffix, label, "ratio", "topdown", suffix == "retiring"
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
    "committed": CPU + "committedInsts",
    "dispatched": CPU + "iew.dispatchedInsts",
    "fetch": FETCH + "fetchBubbles",
    "fetch_max": FETCH + "fetchBubbles_max",
    "recovery": CPU + "commit.recovery_bubble",
    "exec_stall": CPU + "scheduler.exec_stall_cycle",
    "mem_load": CPU + "scheduler.memstall_any_load",
    "mem_store": CPU + "scheduler.memstall_any_store",
}
COUNTERS = {
    name for name, _ in
    (DIRECT_MPKI | RATIOS | HEALTH_COUNTS).values()
} | set(TOPDOWN_COUNTERS.values()) | {
    "simInsts", CPU + "numCycles", "hostSeconds", FETCH + "nisnDist::mean",
}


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


def topdown_metrics(stats, insts, cycles):
    values = {key: stats.get(name) for key, name in TOPDOWN_COUNTERS.items()}
    committed = stats.get(TOPDOWN_COUNTERS["committed"], insts)
    dispatched = values["dispatched"]
    fetch = values["fetch"]
    recovery = values["recovery"]
    memory = sum_present(values["mem_load"], values["mem_store"])
    slots = 8 * cycles
    backend_used = ratio(sum_present(fetch, dispatched, recovery), slots)
    return {
        "td_retiring": ratio(committed, slots),
        "td_frontend": ratio(fetch, slots),
        "td_frontend_latency": ratio(values["fetch_max"], cycles),
        "td_bad_spec": ratio(
            sum_present(dispatched, negate(committed), recovery), slots
        ),
        "td_backend": None if backend_used is None else 1.0 - backend_used,
        "td_core_bound": ratio(
            sum_present(values["exec_stall"], negate(memory)), cycles
        ),
        "td_mem_bound": ratio(memory, cycles),
    }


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
                if name in COUNTERS or L2_SLICES.fullmatch(name):
                    try:
                        current[name] = finite(float(fields[1]))
                    except (IndexError, ValueError):
                        current[name] = None


def parse_trace_stats_file(path: Path) -> dict:
    """Read the final complete dump as ROI and sum host time over all dumps."""
    blocks = list(stats_blocks(path))
    if not blocks:
        raise ValueError("no complete statistics block")
    stats = blocks[-1]
    insts = stats.get("simInsts")
    cycles = stats.get(CPU + "numCycles")
    if insts is None or cycles is None or insts <= 0 or cycles <= 0:
        raise ValueError("invalid ROI simInsts or numCycles")
    host_seconds = stats.get("hostSeconds")
    metrics = {
        "num_dumps": len(blocks),
        "sim_insts": insts,
        "num_cycles": cycles,
        "ipc": ratio(insts, cycles),
        "cpi": ratio(cycles, insts),
        "roi_host_seconds": host_seconds,
        "total_host_seconds": sum_present(
            *(block.get("hostSeconds") for block in blocks)
        ),
        "host_kips": ratio(insts, host_seconds, 0.001),
        "fetch_nisn_mean": stats.get(FETCH + "nisnDist::mean"),
    }
    slices = {}
    for name, value in stats.items():
        match = L2_SLICES.fullmatch(name)
        if match:
            slices.setdefault(match[1], []).append(value)
    for suffix, values in slices.items():
        stats["system.l2.demandMisses::" + suffix] = sum_present(*values)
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
    metrics.update(topdown_metrics(stats, insts, cycles))
    return metrics


def parse_metadata(archive_dir: Path) -> dict:
    """Read key-value metadata while skipping issue bullets and headings."""
    metadata = {}
    path = archive_dir / "metadata.txt"
    if path.is_file():
        for line in path.read_text(encoding="utf-8").splitlines():
            key, sep, value = line.partition(":")
            if sep and re.fullmatch(r"[\w.-]+", key.strip()):
                metadata[key.strip()] = value.strip()
    return metadata


def valid_trace_name(name):
    return name not in ("", ".", "..") and Path(name).name == name


def read_checkpoints_manifest(
    archive_dir: Path,
) -> tuple[
    str | None, list[str], dict[str, int], list[str], dict[str, int] | None
]:
    """Read selected traces, requested ROI lengths, and window policy."""
    path = archive_dir / "checkpoints.lst"
    if not path.is_file():
        return None, [], {}, [], None
    data = path.read_bytes()
    names = {}
    expected = {}
    notes = []
    windows = []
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
                expected[name] = sample
                warmup = int(fields[3]) + int(fields[4])
            except ValueError:
                continue
            windows.append((warmup, sample, warmup + sample))
    window_stats = {
        f"{bound.__name__}_{key}": bound(values)
        for key, values in zip(("warmup", "sample", "total"), zip(*windows))
        for bound in (min, max)
    }
    return (
        hashlib.sha256(data).hexdigest(), list(names), expected, notes,
        window_stats or None,
    )


def passed_mtime(archive_dir):
    try:
        return (archive_dir / "passed.lst").stat().st_mtime_ns
    except FileNotFoundError:
        return None


def stats_path(archive_dir, root, name):
    path = root / name / "stats.txt"
    if not path.is_file() and root != archive_dir:
        return archive_dir / name / "stats.txt"
    return path


def trace_candidates(archive_dir):
    root = archive_dir / "spec_all"
    nested = sorted(root.glob("*/stats.txt"))
    direct = sorted(
        path for path in archive_dir.glob("*/stats.txt") if path.parent != root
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
        path = stats_path(archive_dir, root, name)
        if mtime is not None:
            if path.is_file():
                names.append(name)
        elif not (path.parent / "abort").exists():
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
    if archived.is_file():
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
            if not math.isfinite(weight) or weight < 0 or name in seen:
                raise ValueError(f"invalid or duplicate trace weight: {name}")
            seen.add(name)
            weights[workload][name] = weight
    return weights


def weighted_workloads(traces, weights):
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
    for key in METRIC_SPECS:
        values = [row[key] for row in rows if row[key] is not None]
        try:
            overall[key] = statistics.fmean(values) if values else None
        except OverflowError:
            overall[key] = finite(sum(value / len(values) for value in values))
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
        workloads = weighted_workloads(traces, weights)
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
    subset = summary | {
        "expected_traces": expected,
        "scorable_count": len(traces),
        "expected_count": len(expected),
        "complete": (
            bool(traces) and set(expected) <= traces.keys() and not failed
        ),
        "failed_traces": failed,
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
    candidates, root, mtime = trace_candidates(archive_dir)
    weights_path = find_weights(archive_dir, benchmark_type, weights_path)
    weights = read_weights(weights_path.read_bytes()) if weights_path else None
    weighted_names = (
        {name for points in weights.values() for name in points}
        if weights is not None else None
    )
    traces, failed = {}, {}
    for name in candidates:
        if allowed_traces is not None and name not in allowed_traces:
            continue
        path = stats_path(archive_dir, root, name)
        if mtime is None and (path.parent / "abort").exists():
            failed[name] = "abort marker"
            continue
        try:
            row = parse_trace_stats_file(path)
            if weighted_names is not None and name not in weighted_names:
                raise ValueError("missing SimPoint weight")
        except (OSError, ValueError) as error:
            failed[name] = str(error)
        else:
            row["expected_sample_insts"] = samples.get(name)
            traces[name] = row
    expected = expected if manifest_hash is not None else candidates
    if allowed_traces is not None:
        expected = [name for name in expected if name in allowed_traces]
    for name in expected:
        if name not in traces:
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
        "scorable_count": len(traces),
        "expected_count": expected_count,
        "complete": (
            bool(traces) and len(traces) == expected_count and not failed
        ),
        "failed_traces": failed,
        "weights": weights,
    }
    return aggregate_traces(summary, traces, weights)


def write_json_atomic(path, data):
    """Publish JSON in a single rename after the write succeeds."""
    path.parent.mkdir(parents=True, exist_ok=True)
    stream = NamedTemporaryFile(
        mode="w", encoding="utf-8", dir=path.parent, delete=False
    )
    temporary = Path(stream.name)
    try:
        with stream:
            json.dump(data, stream, allow_nan=False, indent=2)
            stream.write("\n")
        os.replace(temporary, path)
    finally:
        temporary.unlink(missing_ok=True)


def read_summary(path):
    try:
        summary = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    if isinstance(summary, dict) and (
        summary.get("schema_version") == SUMMARY_SCHEMA_VERSION
        and isinstance(summary.get("traces"), dict)
    ):
        return summary
    return None


def cache_signature(archive_dir, benchmark_type, weights_path):
    manifest_hash, *_ = read_checkpoints_manifest(archive_dir)
    mtime = passed_mtime(archive_dir)
    weights = find_weights(archive_dir, benchmark_type, weights_path)
    adhoc = None
    if mtime is None:
        names, root, _ = trace_candidates(archive_dir)
        adhoc = []
        for name in names:
            path = stats_path(archive_dir, root, name)
            info = path.stat()
            adhoc.append([
                str(path), info.st_mtime_ns, info.st_size,
                (path.parent / "abort").exists(),
            ])
    return {
        "archive_dir": str(archive_dir),
        "passed_mtime_ns": mtime,
        "manifest_sha256": manifest_hash,
        "weights_sha256": (
            hashlib.sha256(weights.read_bytes()).hexdigest()
            if weights else None
        ),
        "adhoc_stats": adhoc,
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
    embedded = archive_dir / "metrics_summary.json"
    summary = None
    if use_cache and weights_path is None:
        summary = read_summary(embedded)
    if summary is None:
        suite = benchmark_type or parse_metadata(archive_dir).get(
            "benchmark_type", ""
        ) or archive_dir.parent.name
        cache = None
        if cache_dir is not None:
            if not valid_trace_name(suite):
                raise ValueError(f"invalid suite name: {suite!r}")
            cache = Path(cache_dir) / suite / f"{archive_dir.name}.json"
            signature = cache_signature(archive_dir, suite, weights_path)
            if use_cache:
                candidate = read_summary(cache)
                if candidate and candidate.get("cache_signature") == signature:
                    summary = candidate
        if summary is None:
            summary = aggregate_archive(archive_dir, suite, weights_path)
            if cache is not None and signature == cache_signature(
                archive_dir, suite, weights_path
            ):
                summary["cache_signature"] = signature
                write_json_atomic(cache, summary)
    if allowed_traces is not None:
        return filter_summary(
            summary, allowed_traces, benchmark_type, weights_path
        )
    if write_summary:
        write_json_atomic(embedded, summary)
    return summary
