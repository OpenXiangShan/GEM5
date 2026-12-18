#!/usr/bin/env python3
"""Report KMHV3 Classic Cache prefetch data from paired measurement windows."""

import argparse
import csv
import json
import math
from pathlib import Path
import re


VECTORS = (
    "candidates allocated issued snoop cancelled redundantCache redundantMshr "
    "redundantWb waiting"
).split()
OUTCOMES = (
    "filled mergedFill failed timely lateMerged lateNotReady permission writeFirst "
    "unusedEvicted unusedInvalidated inFlight resident other"
).split()
VECTORS += [f"{phase}.{key}" for phase in ("roi", "carry") for key in OUTCOMES]
SCALARS = (
    "reads writes misses shadowReads replayMiss pollutionAll benefitAll "
    "pollutionSelected benefitSelected"
).split()
NATIVE = ("pfIssued", "pfUseful", "demandMshrMisses")
QUEUES = ("pfEnqueued_srcs", "pfSquashedDemand_srcs", "pfSquashedFull_srcs")
QUEUE_SCALARS = "pfIdentified pfGenerated pfFiltered pfDequeued pfOffloaded".split()


def require(condition, message):
    if not condition:
        raise ValueError(message)


def phase(path, section):
    raw = path.read_text()
    blocks = re.findall(
        r"^-+ Begin Simulation Statistics -+\s*\n(.*?)^-+ End Simulation Statistics +-+",
        raw, re.M | re.S,
    )
    require(len(blocks) == section == raw.count("Begin Simulation Statistics"),
            f"{path}: expected exactly {section} complete statistics sections")
    stats = {}
    for line in blocks[-1].splitlines():
        fields = line.split("#", 1)[0].split()
        if not fields:
            continue
        key = fields[0]
        require(len(fields) >= 2 and key not in stats, f"{path}: invalid {key}")
        stats[key] = float(fields[1]) if not fields[1].isdigit() else int(fields[1])
    return stats


def ratio(a, b):
    return a / b if b else None


def present(stats, key):
    val = stats[key]
    require(math.isfinite(val) and val >= 0, f"invalid {key}: {val}")
    return val


def vector(stats, prefix, field, sources):
    v = {s: present(stats, f"{prefix}{field}::{s}") for s in sources}
    require(sum(v.values()) == present(stats, f"{prefix}{field}::total"),
            f"{prefix}{field}: invalid source total")
    return v


def native(stats, prefix, sources, verify):
    if prefix + ".pfIssued" not in stats:
        return None, None
    raw = {k: present(stats, f"{prefix}.{k}") for k in NATIVE}
    for k in QUEUE_SCALARS:
        if f"{prefix}.{k}" in stats:
            raw[k] = present(stats, f"{prefix}.{k}")
    queue = None
    if f"{prefix}.pfGenerated" in stats and f"{prefix}.pfDequeued" in stats:
        # New queue vectors use nozero. pfMatrix identifies a patched run.
        queue = {}
        for k in QUEUES:
            p = f"{prefix}.{k}::"
            queue[k] = {s: stats.get(p + s, 0) for s in sources}
            require(sum(queue[k].values()) == stats.get(p + "total", 0),
                    f"{p} invalid source total")
        if verify:
            removed_demand = f"{prefix}.pfRemovedDemand"
            removed_full = f"{prefix}.pfRemovedFull"
            if removed_demand in stats:
                require(sum(queue[QUEUES[1]].values()) == stats[removed_demand],
                        f"{prefix}.pfSquashedDemand_srcs disagrees with pfRemovedDemand")
            # The legacy full counter includes the translation queue.
            if removed_full in stats:
                require(sum(queue[QUEUES[2]].values()) <= stats[removed_full],
                        f"{prefix}.pfSquashedFull_srcs exceeds pfRemovedFull")
    if verify:
        for k, val in native_metrics(raw).items():
            saved = stats[f"{prefix}.{k}"]
            ok = not math.isfinite(saved) if val is None else math.isclose(
                val, saved, rel_tol=1e-6, abs_tol=0.00000051)
            require(ok, f"{prefix}.{k}: computed {val}, gem5 printed {saved}")
    return raw, queue


def native_metrics(raw):
    if not raw:
        return dict(accuracy=None, coverage=None)
    useful = raw["pfUseful"]
    return dict(accuracy=ratio(useful, raw["pfIssued"]),
                coverage=ratio(useful, useful + raw["demandMshrMisses"]))


def read_point(path, section):
    s = phase(path, section)
    insts = present(s, "simInsts")
    cycles = present(s, "system.cpu.numCycles")
    require(insts > 0 and cycles > 0, f"{path}: empty measurement")
    prefixes = sorted(k.removesuffix(".pfMatrix.reads") for k in s
                      if k.endswith(".pfMatrix.reads"))
    require("system.cpu.dcache" in prefixes, f"{path}: missing KMHV3 single-core matrix")
    groups = {}
    for prefix in prefixes:
        layer = ("L1D" if prefix == "system.cpu.dcache" else
                 "LLC" if prefix == "system.l3" else
                 "L2" if re.fullmatch(
                     r"system\.(l2_wrappers[0-9]*(\.slices[0-9]*\.inner_cache)|l2_caches[0-9]*)",
                     prefix) else None)
        require(layer, f"{path}: unsupported cache {prefix}")
        p = prefix + ".pfMatrix."
        sources = sorted(k.rsplit("::", 1)[1] for k in s
                         if k.startswith(p + "issued::") and not k.endswith("::total"))
        require(sources, f"{path}: missing source labels")
        vectors = {k: vector(s, p, k, sources) for k in VECTORS}
        for src in sources:
            def n(key):
                return vectors[key][src]
            require(n("candidates") == n("allocated") + n("redundantCache") +
                    n("redundantMshr") + n("redundantWb"),
                    f"{path}: {prefix} {src} candidate accounting")
            require(n("issued") == n("roi.filled") + n("roi.failed") + n("roi.inFlight"),
                    f"{path}: {prefix} {src} response accounting")
            require(n("roi.timely") <= n("roi.filled") and
                    n("roi.timely") + n("roi.lateMerged") + n("roi.lateNotReady") <= n("issued"),
                    f"{path}: {prefix} {src} use accounting")
        scalars = {k: present(s, p + k) for k in SCALARS}
        shadows = present(s, p + "shadowCount")
        require(shadows in (0, 2, 3), f"{path}: unexpected shadow count")
        if shadows:
            r = scalars
            require(r["shadowReads"] == r["reads"] and
                    r["pollutionAll"] <= r["replayMiss"] and
                    r["benefitAll"] <= r["shadowReads"] - r["replayMiss"],
                    f"{path}: {prefix} invalid shadow accounting")
        for k in ("shadowReads", "replayMiss", "pollutionAll", "benefitAll",
                  "pollutionSelected", "benefitSelected"):
            if not shadows or (k.endswith("Selected") and shadows != 3):
                scalars[k] = None
        ms = {k: present(s, f"{prefix}.{k}") for k in
              ("mshrAvgEntryNum", "mshrOccupancyRatio", "noMshrBlockedCycles")}
        groups.setdefault(layer, {})[prefix] = dict(
            scalar=scalars, vector=vectors, source_names=sources, mshr=ms,
            shadow_count=shadows,
        )

    for layer, caches in groups.items():
        ps = sorted({p.split(".slices")[0] + ".prefetcher" if ".slices" in p
                     else p + ".prefetcher" for p in caches})
        sources = sorted({src for cache in caches.values() for src in cache["source_names"]})
        groups[layer] = dict(
            caches=caches,
            prefetchers={p: dict(zip(("native", "queue"), native(s, p, sources, True)))
                         for p in ps},
        )
    # AbstractMemory reports request bytes. Its nozero vectors may omit zero totals.
    ctrls = {k.split(".")[1] for k in s if re.match(
        r"system\.mem_ctrls[0-9]*\.(?:bytesRead|bytesWritten|numReads|numWrites)::", k)}
    bytes_ = {key: sum(s.get(f"system.{c}.{key}::total", 0) for c in ctrls)
              if ctrls else None for key in ("bytesRead", "bytesWritten")}
    bytes_["bytesTotal"] = sum(bytes_.values()) if ctrls else None
    cpu = {k: v for k, v in s.items()
           if (k.startswith("system.cpu.scheduler.memstall_") or
               k == "system.cpu.commit.ROBFull") and math.isfinite(v)}
    return dict(insts=insts, cycles=cycles, simSeconds=present(s, "simTicks") / present(s, "simFreq"),
                memory=bytes_, layers=groups, cpu=cpu)


def archive(path, section):
    def plan(file):
        rows = [line.split() for line in (path / file).read_text().splitlines()
                if line.strip() and not line.lstrip().startswith("#")]
        names = [row[0] for row in rows]
        require(names and len(set(names)) == len(names) and all(
            re.fullmatch(r"[A-Za-z0-9_.-]+", n) and n not in (".", "..") for n in names),
            f"{path / file}: empty, duplicate or invalid checkpoint list")
        return {row[0]: row[1:] for row in rows}
    planned, passed = plan("checkpoints.lst"), plan("passed.lst")
    require(planned.keys() == passed.keys(), f"{path}: incomplete archive")
    weights = json.loads((path / "cluster.json").read_text())
    for name, row in planned.items():
        workload, point = name.rsplit("_", 1)
        w = float(weights[workload]["points"][point])
        require(math.isfinite(w) and w >= 0, f"{path}: invalid weight {name}")
        yield name, workload, w, row, path / "spec_all" / name / "m5out/stats.txt"


def combine(items, keys, factor):
    """Sum per-point rates with normalized weights. Missing values stay missing."""
    return {k: (math.fsum(w * obj[k] / factor(p) for w, p, obj in items)
                if all(obj.get(k) is not None for _, _, obj in items) else None)
            for k in keys}


def rates(points):
    coverage = math.fsum(w for w, _ in points)
    require(coverage > 0, "zero SimPoint weight")
    pts = [(w / coverage, p) for w, p in points]
    inst = lambda p: p["insts"]
    cpi = math.fsum(w * p["cycles"] / inst(p) for w, p in pts)
    sec = combine([(w, p, p) for w, p in pts], ("simSeconds",), inst)["simSeconds"]
    mem = combine([(w, p, p["memory"]) for w, p in pts],
                  ("bytesRead", "bytesWritten", "bytesTotal"), inst)
    cpu = combine([(w, p, p["cpu"]) for w, p in pts], pts[0][1]["cpu"], inst)
    layers = {}
    first = pts[0][1]["layers"]
    require(all(p["layers"].keys() == first.keys() for _, p in pts),
            "different cache layers across SimPoints")
    for layer, start in first.items():
        pool = [(w, p, p["layers"][layer]) for w, p in pts]
        require(all(d["caches"].keys() == start["caches"].keys() and
                    d["prefetchers"].keys() == start["prefetchers"].keys()
                    for _, _, d in pool), "different cache topology across SimPoints")
        def scalar_totals(d):
            def add(k):
                vals = [c["scalar"][k] for c in d["caches"].values()]
                return sum(vals) if all(v is not None for v in vals) else None
            return {k: add(k) for k in SCALARS}
        scalars = combine([(w, p, scalar_totals(d)) for w, p, d in pool], SCALARS, inst)
        source_names = sorted({s for c in start["caches"].values() for s in c["source_names"]})
        def source_rates(src):
            return combine([
                (w, p, {k: sum(c["vector"][k][src] for c in d["caches"].values())
                        for k in VECTORS}) for w, p, d in pool], VECTORS, inst)
        sources = {s: source_rates(s) for s in source_names}
        sums = {k: math.fsum(d[k] for d in sources.values()) for k in VECTORS}
        def native_totals(d):
            active = [x["native"] for x in d["prefetchers"].values() if x["native"]]
            if not active:
                return {}
            return {k: sum(x[k] for x in active) for k in active[0]
                    if all(k in x for x in active)}
        n = combine([(w, p, native_totals(d)) for w, p, d in pool],
                    native_totals(start), inst)
        # MSHR state is time-weighted within each point. Sum occupancy in
        # entries across slices; cycles blocked are reported per slice.
        mshr = {cache: {
            **combine([(w, p, d["caches"][cache]["mshr"]) for w, p, d in pool],
                      ("mshrAvgEntryNum", "mshrOccupancyRatio"), lambda p: 1),
            **combine([(w, p, d["caches"][cache]["mshr"]) for w, p, d in pool],
                      ("noMshrBlockedCycles",), inst),
        } for cache in start["caches"]}
        layers[layer] = dict(scalar=scalars, vector=sums, sources=sources, native=n, mshr=mshr)
    return dict(cpi=cpi, ipc=1 / cpi, coverage=coverage, points=len(pts), memory=mem,
                seconds_per_inst=sec, cpu_per_inst=cpu, layers=layers)


def event_metrics(v):
    t, late, wait = (v["roi." + k] for k in ("timely", "lateMerged", "lateNotReady"))
    return dict(
        accuracy_timely=ratio(t, v["issued"]),
        accuracy_including_merged=ratio(t + late, v["issued"]),
        accuracy_including_not_ready=ratio(t + late + wait, v["issued"]),
        timely_over_filled=ratio(t, v["roi.filled"]),
        timeliness=ratio(t, t + late),
        timeliness_ready=ratio(t, t + late + wait),
        late_ratio=ratio(late, t + late),
        unused_ratio=ratio(v["roi.unusedEvicted"] + v["roi.unusedInvalidated"],
                           v["roi.filled"]),
        redundancy=ratio(sum(v[k] for k in ("redundantCache", "redundantMshr", "redundantWb")),
                         v["candidates"]),
        prefetches_per_ki=1000 * v["issued"],
    )


def summarize(test, base):
    require(test["layers"].keys() == base["layers"].keys(), "different paired layers")
    layers = {}
    for layer, d in test["layers"].items():
        s = d["scalar"]
        bs = base["layers"][layer]["scalar"]
        require(d["mshr"].keys() == base["layers"][layer]["mshr"].keys(),
                f"different paired cache topology at {layer}")
        mpki = s["misses"] * 1000
        base_mpki = bs["misses"] * 1000
        metrics = dict(demand_mpki=mpki, base_demand_mpki=base_mpki,
                       effective_coverage=1-mpki/base_mpki if base_mpki else None)
        for key in ("pollutionAll", "benefitAll", "pollutionSelected", "benefitSelected"):
            val = s[key]
            metrics[key + "_mpki"] = val * 1000 if val is not None else None
            metrics[key + "_rate"] = ratio(val, s["shadowReads"]) if val is not None else None
        layers[layer] = dict(
            **metrics, **event_metrics(d["vector"]), native=native_metrics(d["native"]),
            sources={src: event_metrics(v) for src, v in d["sources"].items()},
        )
    memory = {}
    for k, v in test["memory"].items():
        b = base["memory"][k]
        memory[k] = dict(
            per_ki=v * 1000 if v is not None else None,
            bytes_per_second=v / test["seconds_per_inst"]
            if v is not None and test["seconds_per_inst"] else None,
            overhead=v / b - 1 if v is not None and b else None,
        )
    return dict(speedup=base["cpi"]/test["cpi"], layers=layers, memory=memory)


def report(base, test, section):
    require(base.is_dir() == test.is_dir(), "pair two stats files or two archive directories")
    bp = list(archive(base, section)) if base.is_dir() else [
        ("sample_0", "sample", 1.0, [], base)]
    tp = list(archive(test, section)) if test.is_dir() else [
        ("sample_0", "sample", 1.0, [], test)]
    bp.sort()
    tp.sort()
    require([r[:4] for r in bp] == [r[:4] for r in tp], "different plans or SimPoint weights")
    groups = {}
    for (name, workload, w, _, b), (_, _, _, _, t) in zip(bp, tp):
        try:
            row = dict(weight=w, base=read_point(b, section), test=read_point(t, section))
        except (ValueError, KeyError) as exc:
            raise ValueError(f"{name}: {exc}") from exc
        groups.setdefault(workload, {})[name] = row
    out = {}
    for workload, pts in groups.items():
        br, tr = [rates([(r["weight"], r[side]) for r in pts.values()])
                  for side in ("base", "test")]
        out[workload] = dict(base=br, test=tr, paired=summarize(tr, br), points=pts)
    return out


def write_csv(path, data):
    rows = []
    for name, group in data.items():
        tr = group["test"]
        pair = group["paired"]
        for layer, row in pair["layers"].items():
            common = dict(workload=name, layer=layer, points=tr["points"],
                          simpoint_weight=tr["coverage"], ipc=tr["ipc"], cpi=tr["cpi"],
                          speedup=pair["speedup"])
            flat = {k: v for k, v in row.items() if k not in ("sources", "native")}
            traffic = {f"{key}_{field}": val for key, m in pair["memory"].items()
                       for field, val in m.items()}
            rows.append(dict(**common, source="", **flat, **traffic,
                             **{f"native_{k}": v for k, v in row["native"].items()}))
            rows.extend(dict(**common, source=s, **r) for s, r in row["sources"].items())
    columns = list(dict.fromkeys(k for row in rows for k in row))
    with path.open("w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=columns)
        writer.writeheader()
        writer.writerows(rows)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("base", type=Path, help="Base stats.txt or CI archive")
    p.add_argument("test", type=Path, help="Candidate stats.txt or CI archive")
    p.add_argument("--sections", type=int, choices=(1, 2), default=2,
                   help="expected complete sections; use the last as ROI")
    p.add_argument("--json", type=Path, required=True)
    p.add_argument("--csv", type=Path)
    a = p.parse_args()
    try:
        data = report(a.base, a.test, a.sections)
        a.json.write_text(json.dumps(data, indent=2, allow_nan=False) + "\n")
        if a.csv:
            write_csv(a.csv, data)
    except (OSError, ValueError, KeyError) as exc:
        p.exit(1, f"{exc}\n")


if __name__ == "__main__":
    main()
