"""Run the A+B overlap fairness experiment, with a barrier before Pair."""

from __future__ import annotations

import argparse
from collections import defaultdict
import csv
from dataclasses import replace
import hashlib
import json
from pathlib import Path
import re
import resource
import struct
import subprocess
import time

from ..ci import benchmarks, runner
from . import analyze, progress


ROOT = Path(__file__).resolve().parents[3]
DATA = Path("/nfs/home/duxingyu/smt-A-pluse-B-checkpoints/A+B-130-1217")
SINGLE = DATA.parent / "fairness-runtime-1217/gcpt-single-csr.bin"
DRAM = ROOT / "ext/dramsim3/xiangshan_configs/xiangshan_DDR4_8Gb_x8_3200_8ch.ini"
GEM5 = ROOT / "build/RISCV/gem5.opt"
PERIOD = 10000
BASELINES = [(mode, hart) for hart in (0, 1) for mode in ("full1", "solo_a", "solo_b")]
PAIRS = [("pair_a", None), ("pair_b", None)]
INPUTS = {
    "inputs/gcpt-restorer.bin": "a7bd216f4644b5f92be2be25504e5dc969f3cdec237540ef516a4513dc117521",
    "inputs/riscv64-nemu-interpreter-so": "15fa43a0513966fe72eef128065a8d13d824040901e07d16deada93f037134e3",
    "manifest.tsv": "e5f0b5ef9cda4b768c5928d2d81ef6675cd1568f811cce9ef1ae3f8c906250e5",
}
SINGLE_SHA = "6ba175d97234136d63f87bb11802c5692124d0da3d3dfcc6ff919b2638461dce"


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def check_digest(path, expected):
    if sha256(path) != expected:
        raise ValueError(f"SHA256 mismatch for {path}")


def saved_pcs(path):
    # LibCheckpoint dual_core has two one-MiB slots after the three-MiB prefix.
    with subprocess.Popen(["zstd", "-dc", path], stdout=subprocess.PIPE,
                          stderr=subprocess.DEVNULL) as proc:
        data = proc.stdout.read(5 << 20)
        proc.stdout.close()
    if len(data) != 5 << 20:
        raise ValueError(f"Incomplete GCPT prefix in {path}")
    pcs = []
    for hart in (0, 1):
        base = (3 + hart) << 20
        magic, pc = struct.unpack_from("<QQ", data, base + 0xECDB0)
        mhartid, = struct.unpack_from("<Q", data, base + 0xEDFF0 + 8 * 0xF14)
        count, = struct.unpack_from("<Q", data, base + 0xF5FF8)
        if (magic, mhartid, count) != (0xBEEF, hart, 2) or not pc:
            raise ValueError(f"Invalid GCPT slot {hart} in {path}")
        pcs.append(pc)
    return pcs


def select(points, selection):
    if selection == "overlap":
        return list(points.values())
    if selection == "smoke":
        groups = defaultdict(list)
        for point in points.values():
            groups[point["group"]].append(point)
        return [max(group, key=lambda row: row["weight"]) for group in groups.values()]
    names = [name.strip() for name in selection.split(",")]
    if len(set(names)) != len(names) or not set(names) <= points.keys():
        raise ValueError("Expected distinct, exact names from overlap.lst")
    return [points[name] for name in names]


def prepare(selection, warmup, maximum):
    if not 0 < warmup < maximum:
        raise ValueError("Require 0 < warmup < maxinsts")
    for name, digest in INPUTS.items():
        check_digest(DATA / name, digest)
    check_digest(SINGLE, SINGLE_SHA)
    profile = benchmarks.resolve_benchmark(
        "custom-spec06", str(DATA), str(DATA / "json/checkpoints_overlap.json"))
    listed = benchmarks.workloads(replace(profile, listing=DATA / "overlap.lst"))
    images = {work.name: work.image for work in listed}
    weights = json.loads(profile.weights.read_text())
    points = {}
    with (DATA / "manifest.tsv").open() as stream:
        for row in csv.DictReader(stream, delimiter="\t"):
            if row["phase"] != "overlap":
                continue
            name = row["name"]
            group, number = name.rsplit("_", 1)
            weight = float(row["weight"])
            image = DATA / row["checkpoint"]
            if (images.get(name) != image or number != row["point"]
                    or weights[group]["points"][number] != weight or weight <= 0):
                raise ValueError(f"Inconsistent overlap point {name}")
            points[name] = dict(name=name, group=group, weight=weight,
                                harts=[row["hart0"], row["hart1"]],
                                checkpoint=str(image), sha256=row["sha256"])
    if len(points) != 71 or points.keys() != images.keys():
        raise ValueError("Incomplete overlap listing")
    chosen = select(points, selection)
    for point in chosen:
        image = Path(point["checkpoint"])
        check_digest(image, point["sha256"])
        point["pcs"] = saved_pcs(image)
    return dict(points=chosen, warmup=warmup, maxinsts=maximum, interval=PERIOD,
                inputs=INPUTS, single_sha256=SINGLE_SHA, dram_sha256=sha256(DRAM))


def run_name(mode, hart):
    return mode if hart is None else f"{mode}_h{hart}"


def command(plan, point, mode, hart):
    full = mode == "full1"
    config = "idealkmhv3.py" if full else "smt_idealkmhv3.py"
    restorer = DATA / "inputs/gcpt-restorer.bin" if hart is None else SINGLE
    args = [
        str(GEM5), "--outdir=m5out", str(ROOT / "configs/example" / config),
        "--num-cpus=1", "--mem-size=8GB", "--enable-difftest", "--enable-mem-dedup",
        "--ab-report-restore", f"--generic-rv-cpt={point['checkpoint']}",
        f"--difftest-ref-so={DATA}/inputs/riscv64-nemu-interpreter-so",
        f"--gcpt-restorer={restorer}", f"--dramsim3-ini={DRAM}",
        f"--warmup-insts-no-switch={plan['warmup']}", f"--maxinsts={plan['maxinsts']}",
    ]
    if hart is not None:
        args.append(f"--ab-baseline-hart={hart}")
    if not full:
        args.extend(["--smt", "--rob-total-entry=352",
                     f"--smt-progress-interval={plan['interval']}"])
    if mode.endswith("_b"):
        args.append("--enable-spmt")
    return args


def manifest(plan):
    pairs = []
    for point in plan["points"]:
        name = point["name"]

        def stats(mode, hart=None):
            return f"runs/{name}/{run_name(mode, hart)}/m5out/stats.txt"

        threads = []
        for h, workload in enumerate(point["harts"]):
            threads.append(dict(id=h, name=workload,
                                full1=dict(stats=stats("full1", h), tid=0),
                                solo_a=dict(stats=stats("solo_a", h), tid=h),
                                solo_b=dict(stats=stats("solo_b", h), tid=h)))
        pairs.append(dict(pair=name, threads=threads,
                          pair_a=dict(stats=stats("pair_a"), tids=[0, 1]),
                          pair_b=dict(stats=stats("pair_b"), tids=[0, 1]),
                          measurement=dict(mode="first_thread_limit",
                                           target_insts=plan["maxinsts"] - plan["warmup"])))
    return dict(pairs=pairs, fairness=dict(
        slowdown_limit=1.5, slowdown_thresholds=[1.2, 1.5, 2.0],
        progress=dict(enabled=True, interval_cycles=plan["interval"],
                      baseline="solo_roi_mean", include_partial_window=False)))

def verify_restore(log, point, mode, hart):
    expected = {(h, 0 if mode == "full1" else h, pc)
                for h, pc in enumerate(point["pcs"]) if hart is None or h == hart}
    observed = [(int(h), int(tid), int(pc, 16)) for h, tid, pc in re.findall(
        r"A\+B restored hart=(\d+) tid=(\d+) pc=(0x[0-9a-fA-F]+)", log)]
    if set(observed) != expected or len(observed) != len(expected):
        raise ValueError(f"Restored (hart, tid, PC) {observed}, expected {expected}")
    for h, tid, _ in expected:
        if f"difftest hart id set to {h} for tid {tid}" not in log:
            raise ValueError(f"Missing difftest mapping for hart {h}")
    if ("because a thread reached the max instruction count" not in log
            or "Simulated exit code not 0" in log):
        raise ValueError("Simulation did not reach its instruction limit")


def verify_run(directory, plan, point, mode, hart):
    log_path = directory / "log.txt"
    if not (directory / "completed").is_file():
        if log_path.is_file():
            log = log_path.read_text(errors="replace")
            panic = re.search(r"\b(?:panic|fatal): [^\r\n]{1,200}", log)
            diff = re.search(r"Diff at PC, NEMU: 0x[\da-fA-F]+, GEM5: 0x[\da-fA-F]+", log)
            details = [match.group() for match in (panic, diff) if match]
            if details:
                raise ValueError(" | ".join(details))
        raise ValueError("Simulation failed or incomplete")
    verify_restore(log_path.read_text(errors="replace"), point, mode, hart)
    out = directory / "m5out"
    system = json.loads((out / "config.json").read_text())["system"]
    cpu, = system["cpu"]
    full = mode == "full1"
    expected = dict(numThreads=1 if full else 2, enable_difftest=True,
                    enable_mem_dedup=True, enableSpMT=mode.endswith("_b"),
                    warmupInstCount=plan["warmup"], max_insts_any_thread=plan["maxinsts"],
                    difftest_ref_so=str(DATA / "inputs/riscv64-nemu-interpreter-so"),
                    numROBEntries=160 if full else 352)
    if not full:
        expected.update(smtProgressInterval=plan["interval"])
        policy = "SpMT" if mode.endswith("_b") else "Dynamic"
        expected.update({k: v for k, v in analyze.CONFIG_EXPECTED_MODES[policy].items()
                         if k != "enableSpMT"})
    for key, value in expected.items():
        if cpu.get(key) != value:
            raise ValueError(f"CPU {key}={cpu.get(key)}, expected {value}")
    if (system["ab_baseline_hart"] != (-1 if hart is None else hart)
            or system["gcpt_file"] != point["checkpoint"]
            or system["gcpt_restorer_file"] != str(
                SINGLE if hart is not None else DATA / "inputs/gcpt-restorer.bin")
            or system["mem_ranges"] != ["2147483648:10737418240"]):
        raise ValueError("Unexpected GCPT, guest hart, restorer or memory size")
    path = out / "stats.txt"
    if path.read_text().count("End Simulation Statistics") != 2:
        raise ValueError("Expected complete warmup and ROI statistics")
    stats = analyze.read_stats(path, last_block=True)
    cycles = int(stats["system.cpu.numCycles"])
    key = analyze.COMMITTED_STATS[0]
    if full:
        commits = [int(stats[key])]
    else:
        commits = [int(stats.get(f"{key}::{tid}", 0)) for tid in (0, 1)]
        samples = out / progress.SAMPLE_FILE
        windows = progress.merge_windows(samples, PERIOD, PERIOD, cycles, commits)
        if hart is not None:
            # Include warmup, even if gem5 suppresses zero-valued vector entries.
            with samples.open() as stream:
                for row in csv.DictReader(stream):
                    if any(int(row[f"{field}_t{1-hart}"]) for field in ("committed", "active_cycles")):
                        raise ValueError("Solo sibling was active or committed instructions")
        elif not any(w["both_active_cycles"] == PERIOD for w in windows):
            raise ValueError("No complete window with both threads active")
    active = commits if hart is None or full else [commits[hart]]
    if cycles <= 0 or min(active) <= 0:
        raise ValueError("Empty measurement interval")
    return dict(point=point["name"], scenario=run_name(mode, hart),
                cycles=cycles, commits=commits, pcs=point["pcs"] if hart is None
                else [point["pcs"][hart]])


def save(path, data):
    path.write_text(json.dumps(data, indent=2, allow_nan=False) + "\n")


def verify_stage(root, plan, scenarios):
    rows, errors = [], {}
    for point in plan["points"]:
        for mode, hart in scenarios:
            path = root / "runs" / point["name"] / run_name(mode, hart)
            try:
                rows.append(verify_run(path, plan, point, mode, hart))
            except (OSError, ValueError, KeyError) as exc:
                errors[str(path.relative_to(root))] = str(exc)
    stage = "baselines" if scenarios == BASELINES else "pairs"
    save(root / f"{stage}.json", dict(verified=rows, errors=errors))
    if errors:
        raise ValueError(f"Rejected {len(errors)} {stage} runs\n{json.dumps(errors, indent=2)}")
    print(f"Verified {len(rows)} runs for {stage}", flush=True)


def execute(root, plan, scenarios, jobs):
    check_digest(GEM5, plan["gem5_sha256"])
    check_digest(DRAM, plan["dram_sha256"])
    for name, digest in INPUTS.items():
        check_digest(DATA / name, digest)
    check_digest(SINGLE, SINGLE_SHA)
    queue = []
    env = {k: v for k, v in runner.simulation_env().items() if k not in runner.CHECKPOINT_ENV}
    env.update(GEM5_HOME=str(ROOT), PYTHONDONTWRITEBYTECODE="1")
    for point in plan["points"]:
        for mode, hart in scenarios:
            name = f"{point['name']}/{run_name(mode, hart)}"
            path = root / "runs" / name
            if path.exists():
                raise ValueError(f"Refusing to mix results in {path}")
            queue.append(runner.Job(name, name, Path(point["checkpoint"]), path,
                                    command(plan, point, mode, hart), env))
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    with runner.cancellation_signals() as cancel:
        runner.run_jobs(queue, runner.RunnerConfig(), jobs, cancelled=cancel.is_set,
                        deadline=time.monotonic() + 10 * 3600)
    verify_stage(root, plan, scenarios)


PAIR_COLUMNS = {
    "stp_a": "STP A", "stp_b": "STP B",
    "f_min_a": "F_min A", "f_min_b": "F_min B",
    "d_max_a": "D_max A", "d_max_b": "D_max B",
    "u_a": "U A", "u_b": "U B",
}
METRICS = (*PAIR_COLUMNS, "pair_a_full1_efficiency", "pair_b_full1_efficiency",
           "partition_cost_b")
THREAD_METRICS = ("full1_ipc", "solo_a_ipc", "solo_b_ipc", "pair_a_ipc",
                  "pair_b_ipc", "s_i_a", "s_i_b", "e_i_a", "e_i_b", "p_i_a", "p_i_b")


def weighted_rows(points, summaries, metrics=METRICS):
    groups = defaultdict(list)
    for point in points:
        groups[point["group"]].append(point)
    rows = []
    for group, members in groups.items():
        total = sum(point["weight"] for point in members)
        values = {
            k: sum(point["weight"] * summaries[point["name"]][k]
                   for point in members) / total for k in metrics
        }
        rows.append(dict(workload=group, points=len(members), selected_weight=total, **values))
    means = {key: sum(row[key] for row in rows) / len(rows) for key in metrics}
    return rows + [dict(workload="equal_group_mean", points=len(points),
                        selected_weight="", **means)]


def weighted_thread_rows(points, results):
    # Keep guest harts separate even though both Full1 runs use hardware TID 0.
    by_hart = {0: {}, 1: {}}
    for result in results:
        for thread in result["threads"]:
            by_hart[thread["thread_id"]][result["pair"]] = thread
    names = {point["group"]: point["harts"] for point in points}
    weighted = [weighted_rows(points, by_hart[hart], THREAD_METRICS) for hart in (0, 1)]
    rows = []
    for group in zip(*weighted):
        for hart, row in enumerate(group):
            thread = names.get(row["workload"], ("", ""))[hart]
            rows.append(dict(thread_id=hart, thread=thread, **row))
    return rows


def normalized_ipc_rows(threads, pairs):
    # P_i and E_i already use each point's own Full1 IPC as the denominator.
    by_workload = {row["workload"]: row for row in pairs}
    rows = []
    for thread in threads:
        pair = by_workload[thread["workload"]]
        for mode in ("a", "b"):
            retention = thread[f"e_i_{mode}"]
            rows.append(dict(
                workload=thread["workload"], thread_id=thread["thread_id"],
                thread=thread["thread"], mode=mode.upper(),
                full_norm=1.0, solo_norm=thread[f"p_i_{mode}"], pair_norm=retention,
                s_i=thread[f"s_i_{mode}"], e_i=retention,
                u=pair[f"u_{mode}"], f_min=pair[f"f_min_{mode}"],
            ))
    return rows


def hart_label(row):
    hart = str(row["thread_id"])
    return f"{hart} ({row['thread']})" if row["thread"] else hart


def report(root, plan):
    results = [analyze.compute(item) for item in analyze.load_manifests(root / "manifest.json")]
    summaries = {r["summary"]["pair"]: r["summary"] for r in results}
    rows = weighted_rows(plan["points"], summaries)
    threads = weighted_thread_rows(plan["points"], results)
    normalized = normalized_ipc_rows(threads, rows)
    out = root / "results"
    analyze.write_batch_outputs(results, out)
    for name, data in (("weighted.csv", rows), ("weighted_threads.csv", threads),
                       ("normalized_ipc.csv", normalized)):
        with (out / name).open("w", newline="") as stream:
            writer = csv.DictWriter(stream, fieldnames=data[0].keys())
            writer.writeheader()
            writer.writerows(data)
    lines = [
        "## A+B overlap fairness", "",
        f"Verified {len(results)*6} baselines and {len(results)*2} Pair runs "
        f"across {len(results)} selected point(s).",
        f"First thread to {plan['warmup']:,} instructions resets stats. "
        f"First thread to {plan['maxinsts']:,} ends the run.",
        "A uses dynamic sharing. B uses SpMT.", "",
        "Ratios are computed per point before weighting. Weights are normalized within "
        "each selected group. Each group contributes equally to `equal_group_mean`.",
        "U (Unfairness) is the largest slowdown divided by the smallest. "
        "A value of 1 means equal slowdown.", "",
        "| Workload | Points | " + " | ".join(PAIR_COLUMNS.values()) + " |",
        "|---|---:|" + "---:|" * len(PAIR_COLUMNS),
    ]
    for row in rows:
        values = " | ".join(f"{row[k]:.4f}" for k in PAIR_COLUMNS)
        lines.append(f"| {row['workload']} | {row['points']} | {values} |")
    lines.extend([
        "", "### Per-thread IPC and performance retention", "",
        "Full_i is the single-thread Full1 baseline. Solo runs hart i alone in the "
        "selected SMT mode. Pair runs both harts together.",
        "`S_i = Pair / Solo` and `E_i = Pair / Full_i` (performance retention).", "",
        "| Workload | Hart i | Mode | Full_i (IPC) | Solo (IPC) | Pair (IPC) | S_i | E_i |",
        "|---|---|---|---:|---:|---:|---:|---:|",
    ])
    for row in threads:
        for mode in ("a", "b"):
            lines.append(
                f"| {row['workload']} | {hart_label(row)} | {mode.upper()} | {row['full1_ipc']:.4f} | "
                f"{row[f'solo_{mode}_ipc']:.4f} | {row[f'pair_{mode}_ipc']:.4f} | "
                f"{row[f's_i_{mode}']:.4f} | {row[f'e_i_{mode}']:.2%} |"
            )
    lines.extend([
        "", "### Normalized IPC (Full IPC = 1.0)", "",
        "Each hart uses its own Full1 IPC at each point. Solo and Pair show "
        "`Solo / Full_i` and `Pair / Full_i`. E_i shows the same Pair ratio as a percentage.",
        "S_i uses Solo as its baseline. U and F_min describe both harts in the same mode.", "",
        "| Workload | Hart i | Mode | Full | Solo | Pair | S_i | E_i | U | F_min |",
        "|---|---|---|---:|---:|---:|---:|---:|---:|---:|",
    ])
    for row in normalized:
        lines.append(
            f"| {row['workload']} | {hart_label(row)} | {row['mode']} | "
            f"{row['full_norm']:.4f} | {row['solo_norm']:.4f} | {row['pair_norm']:.4f} | "
            f"{row['s_i']:.4f} | {row['e_i']:.2%} | {row['u']:.4f} | {row['f_min']:.4f} |"
        )
    summary = "\n".join(lines) + "\n"
    (out / "summary.md").write_text(summary)
    print(summary)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--stage", choices=("all", "prepare", "baselines", "pairs", "analyze"),
                        default="all")
    parser.add_argument("--points", help="smoke (default), overlap, or comma-separated exact names")
    parser.add_argument("--warmup", type=int)
    parser.add_argument("--maxinsts", type=int)
    parser.add_argument("--jobs", type=int, default=6)
    args = parser.parse_args()
    root = args.output.resolve()
    if args.stage in ("all", "prepare"):
        if root.exists():
            parser.error("Use a new output directory")
        plan = prepare(args.points or "smoke", 100000 if args.warmup is None else args.warmup,
                       500000 if args.maxinsts is None else args.maxinsts)
        root.mkdir(parents=True)
        save(root / "plan.json", plan)
        save(root / "manifest.json", manifest(plan))
        print(f"Selected {len(plan['points'])} overlap points", flush=True)
    else:
        if any(x is not None for x in (args.points, args.warmup, args.maxinsts)):
            parser.error("Selection and limits are fixed by prepare")
        plan = json.loads((root / "plan.json").read_text())
        if manifest(plan) != json.loads((root / "manifest.json").read_text()):
            raise ValueError("Manifest no longer matches plan")
        if args.stage in ("pairs", "analyze"):
            verify_stage(root, plan, BASELINES)
    if args.stage in ("all", "baselines"):
        if (root / "runs").exists():
            parser.error("Refusing to overwrite an existing baseline run")
        plan["gem5_sha256"] = sha256(GEM5)
        plan["revision"] = subprocess.check_output(
            ["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip()
        save(root / "plan.json", plan)
        execute(root, plan, BASELINES, args.jobs)
    if args.stage in ("all", "pairs"):
        execute(root, plan, PAIRS, args.jobs)
    if args.stage in ("all", "analyze"):
        if args.stage == "analyze":
            verify_stage(root, plan, PAIRS)
        report(root, plan)


if __name__ == "__main__":
    main()
