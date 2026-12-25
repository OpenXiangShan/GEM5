#!/usr/bin/env python3
"""Freeze a strict constant threshold per PC from a selective_constant run.

The W512 row counts the baseline. Each smaller row counts only additional
Rename opportunities in [window, 512). Never sum rows for different windows.
A zero-risk choice must have positive support, no stale-value errors and no
loss of constant membership at Commit. Unseen PCs use W512 on replay.
"""

import argparse
import csv
import json
from collections import defaultdict
from pathlib import Path


def read_profile(path, counts):
    with path.open() as stream:
        for row in csv.DictReader(stream):
            pc, window = row["pc"], int(row["window"])
            trials, wrong, broken = (int(row[key]) for key in
                                     ("trials", "wrong", "broken"))
            if not (0 <= wrong <= trials and 0 <= broken <= trials):
                raise ValueError(f"Invalid counts in {path}: {row}")
            entry = counts[pc].setdefault(window, [0, 0, 0])
            entry[0] += trials
            entry[1] += wrong
            entry[2] += broken


def choose(counts, minimum):
    policy = {}
    for pc, rows in counts.items():
        for window, (trials, wrong, broken) in sorted(rows.items()):
            if minimum <= window < 512 and trials and not (wrong or broken):
                policy[pc] = window
                break
    return policy


def write_policy(path, policy):
    path.write_text(json.dumps(policy, sort_keys=True, indent=2) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile", type=Path,
                        help="oracle_lvp_windows.csv or a SPEC06 CI archive")
    parser.add_argument("output", type=Path, help="JSON file or CI policy directory")
    parser.add_argument("--min-window", type=int, choices=(32, 64, 128, 256),
                        default=32)
    args = parser.parse_args()
    if args.profile.is_file():
        counts = defaultdict(dict)
        read_profile(args.profile, counts)
        write_policy(args.output, choose(counts, args.min_window))
        return

    # Pool all slices and inputs of the same benchmark. Only the workload
    # name is needed to find its map at replay; no per-slice tuning.
    profiles = defaultdict(lambda: defaultdict(dict))
    workloads = {}
    points = (args.profile / "checkpoints.lst").read_text().splitlines()
    if not points:
        parser.error("Empty checkpoint list")
    for line in points:
        point, relative = line.split()[:2]
        workload = relative.split("/")[0]
        benchmark = workload.split("_")[0]
        workloads[workload] = benchmark
        path = args.profile / "spec_all" / point / "m5out"
        read_profile(path / "oracle_lvp_windows.csv", profiles[benchmark])
    args.output.mkdir(parents=True, exist_ok=True)
    for workload, benchmark in workloads.items():
        write_policy(args.output / (workload + ".json"),
                     choose(profiles[benchmark], args.min_window))


if __name__ == "__main__":
    main()
