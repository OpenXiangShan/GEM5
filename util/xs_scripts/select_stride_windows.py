#!/usr/bin/env python3
"""Build a per-slice stride policy from other slices of the same benchmark."""

import argparse
import csv
import json
from collections import Counter, defaultdict
from pathlib import Path

WINDOWS = (3, 4, 8, 16, 32, 64, 128, 256, 512, 1024)


def read_profile(path):
    counts = Counter()
    with path.open() as stream:
        for row in csv.DictReader(stream):
            if row["pattern"] == "constant":
                continue
            pc, window = row["pc"], int(row["window"])
            trials, wrong, broken = (
                int(row[k]) for k in ("trials", "wrong", "broken")
            )
            if (row["pattern"] != "stride" or window not in WINDOWS or
                    not (0 <= wrong <= trials and 0 <= broken <= trials)):
                raise ValueError(f"Invalid stride profile in {path}: {row}")
            counts[pc, window, "trials"] += trials
            counts[pc, window, "failures"] += wrong + broken
    return counts


def choose(training, minimum):
    policy = {}
    for (pc, window, key), trials in training.items():
        if key != "trials" or not trials or window < minimum:
            continue
        if not training[pc, window, "failures"]:
            policy[pc] = min(window, policy.get(pc, window))
    return policy


def generate(archive, output, minimum):
    groups = defaultdict(list)
    for line in (archive / "checkpoints.lst").read_text().splitlines():
        point, relative = line.split()[:2]
        if point != relative.replace("/", "_"):
            raise ValueError(f"Unexpected checkpoint layout: {line}")
        groups[point.split("_")[0]].append(point)
    if not groups:
        raise ValueError("Empty checkpoint list")

    output.mkdir(parents=True, exist_ok=True)
    for points in groups.values():
        total = Counter()
        profiles = {}
        for point in points:
            path = archive / "spec_all" / point
            if not (path / "completed").is_file():
                raise ValueError(f"Missing completed slice {point}")
            profiles[point] = read_profile(path / "m5out/oracle_lvp_stride.csv")
            total.update(profiles[point])
        for point, held_out in profiles.items():
            policy = choose(total - held_out, minimum)
            (output / (point + ".json")).write_text(
                json.dumps(policy, sort_keys=True, indent=2) + "\n"
            )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--min-window", type=int, choices=WINDOWS, default=128)
    args = parser.parse_args()
    generate(args.archive, args.output, args.min_window)
