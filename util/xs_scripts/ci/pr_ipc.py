"""Print the single-core SPEC IPC table for PR Quick Check."""

import math
import re
import sys
from pathlib import Path
from statistics import geometric_mean


def read_sample(archive, slices):
    if set((archive / "passed.lst").read_text().splitlines()) != set(slices):
        raise ValueError(f"Incomplete SPEC slice set in {archive}")
    metadata = dict(
        line.split(": ", 1)
        for line in (archive / "metadata.txt").read_text().splitlines()
    )
    values = []
    for name in slices:
        stats = (archive / "spec_all" / name / "m5out/stats.txt").read_text()
        # run_perf_ci has verified the final dump is complete.
        measured = stats.split("Begin Simulation Statistics")[-1]
        insts = int(re.search(r"^simInsts\s+(\d+)", measured, re.M)[1])
        ipc = float(re.search(r"^system\.cpu\.ipc\s+(\S+)", measured, re.M)[1])
        # The instruction stop can overshoot by one commit group.
        if abs(insts - 4_000_000) > 32 or not math.isfinite(ipc) or ipc <= 0:
            raise ValueError(
                f"Invalid measurement for {name}: {insts} instructions, IPC {ipc}"
            )
        values.append(ipc)
    return metadata, values


if __name__ == "__main__":
    listing = Path("spec06.lst").read_text().splitlines()
    slices = [row.split()[0] for row in listing]
    if not slices:
        raise ValueError("No SPEC slices to report")
    pr, current = read_sample(Path(sys.argv[-1]), slices)
    if len(sys.argv) == 2:
        print(f"### SPEC06 IPC\n\nTested `{pr['commit'][:12]}`\n")
        print("| Slice | IPC |\n| --- | ---: |")
        for name, ipc in zip(slices, current):
            print(f"| {name} | {ipc:.6f} |")
        print(f"| Geometric mean | {geometric_mean(current):.6f} |")
        sys.exit(0)
    base, baseline = read_sample(Path(sys.argv[1]), slices)
    for key in ("checkpoint_root", "config_path"):
        if pr[key] != base[key]:
            raise ValueError(f"Different {key} for PR and base")
    print("### SPEC06 IPC\n")
    print(
        f"Base `{base['commit'][:12]}`, tested merge `{pr['commit'][:12]}`, "
        f"{len(slices)} regular slices\n"
    )
    if pr["ref_so"] != base["ref_so"]:
        print(
            f"NEMU reference changed: base `{base['ref_so']}`, "
            f"PR `{pr['ref_so']}`.\n"
        )
    if pr["extra_args"] != base["extra_args"]:
        print(
            "Simulation arguments changed, so the IPC difference may also "
            "reflect different run settings.\n"
            f"Base arguments: `{base['extra_args']}`\n\n"
            f"PR arguments: `{pr['extra_args']}`\n"
        )
    print(
        "| Slice | Base IPC | PR IPC | Change |\n| --- | ---: | ---: | ---: |"
    )
    rows = list(zip(slices, baseline, current))
    rows.append(
        ("Geometric mean", geometric_mean(baseline), geometric_mean(current))
    )
    for name, before, after in rows:
        print(
            f"| {name} | {before:.6f} | {after:.6f} | {after / before - 1:+.2%} |"
        )
