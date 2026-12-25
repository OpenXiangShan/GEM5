#!/usr/bin/env python3
"""Freeze a strict constant threshold per PC from a selective_constant run.

The W512 row counts the baseline. Each smaller row counts only additional
Rename opportunities in [window, 512). Never sum rows for different windows.
By default, require positive support, no stale-value errors and no loss of
constant membership at Commit. With --match-512, maximize added predictions
at the benchmark's W512 error and break rates. Unseen PCs retain W512.
"""

import argparse
import csv
import json
from collections import defaultdict
from pathlib import Path


def read_profile(path, counts):
    with path.open() as stream:
        reader = csv.DictReader(stream)
        required = {"pc", "window", "trials", "wrong", "broken"}
        if not required.issubset(reader.fieldnames or []):
            raise ValueError(f"Invalid constant profile header in {path}")
        for row in reader:
            pc, window = row["pc"], int(row["window"])
            if window not in (32, 64, 128, 256, 512):
                raise ValueError(f"Invalid window in {path}: {row}")
            trials, wrong, broken = (
                int(row[key]) for key in ("trials", "wrong", "broken")
            )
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


def _candidates(rows, minimum):
    """Drop dominated windows, preferring larger windows on exact ties."""
    options = {w: v for w, v in rows.items() if minimum <= w < 512 and v[0]}

    def dominates(a, b):
        n, wrong, broken = options[a]
        m, errors, breaks = options[b]
        return (
            n >= m and wrong <= errors and broken <= breaks
            and (options[a] != options[b] or a > b)
        )

    return {w: v for w, v in options.items()
            if not any(dominates(k, w) for k in options)}


def _maximize(options, fixed_trials, base, rates):
    """Solve the multiple-choice knapsack using integral error budgets."""
    import numpy as np
    from scipy.optimize import Bounds, LinearConstraint, milp
    from scipy.sparse import coo_matrix

    # Each PC may use at most one override. No override means W512.
    variables = []
    rows, cols, data = [], [], []
    upper = fixed_trials
    for index, (pc, choices) in enumerate(options.items()):
        upper += max(v[0] for v in choices.values())
        for window, (trials, wrong, broken) in sorted(choices.items()):
            j = len(variables)
            variables.append((pc, window, trials))
            for i, cost in ((index, 1), (len(options), wrong),
                            (len(options) + 1, broken)):
                if cost:
                    rows.append(i)
                    cols.append(j)
                    data.append(float(cost))
    n = len(variables)
    matrix = coo_matrix(
        (data, (rows, cols)), shape=(len(options) + 2, n)
    ).tocsc()
    objective = [-trials for pc, window, trials in variables]

    def budgets(count):
        return [count * errors // base for errors in rates]

    # At an upper bound U on trials, floor(U * error_rate) relaxes each
    # constraint. The new optimum is itself an upper bound. Once both
    # budgets stabilize the solution is feasible and optimal for the ratios.
    while True:
        limits = [1] * len(options) + budgets(upper)
        result = milp(
            objective, integrality=np.ones(n), bounds=Bounds(0, 1),
            constraints=LinearConstraint(matrix, -np.inf, limits),
            options={"mip_rel_gap": 0.0},
        )
        if not result.success:
            raise RuntimeError(result.message)
        optimum = fixed_trials + round(-result.fun)
        if budgets(optimum) == budgets(upper):
            break
        upper = optimum
    policy = {pc: w for bit, (pc, w, _) in zip(result.x, variables) if bit > 0.5}
    totals = [sum(options[pc][w][i] for pc, w in policy.items()) for i in range(3)]
    if (totals[0] + fixed_trials != optimum or
            any(e > limit for e, limit in zip(totals[1:], budgets(optimum)))):
        raise RuntimeError("Solver returned an inconsistent PC policy")
    return policy


def match_512(counts, minimum):
    """Keep both incremental error rates no higher than W512 on this trace."""
    base, wrong, broken = (
        sum(rows.get(512, (0, 0, 0))[i] for rows in counts.values())
        for i in range(3)
    )
    if not base:
        return choose(counts, minimum)
    rates = wrong, broken
    fixed, remaining = {}, {}
    for pc, rows in sorted(counts.items()):
        choices = _candidates(rows, minimum)
        if not choices:
            continue
        top = min(choices)
        if not any(choices[top][1:]):
            fixed[pc] = top
        else:
            remaining[pc] = choices
    fixed_trials = sum(counts[pc][w][0] for pc, w in fixed.items())

    # Eliminate options that exceed either rate even with the most
    # favorable contributions from every other PC.
    for i, errors in enumerate(rates, 1):
        def cost(v):
            return v[i] * base - v[0] * errors

        best = {pc: min(0, min(map(cost, choices.values())))
                for pc, choices in remaining.items()}
        credit = fixed_trials * errors - sum(best.values())
        for pc, lower in best.items():
            choices = remaining[pc]
            remaining[pc] = {w: v for w, v in choices.items()
                             if cost(v) <= credit + lower}
            if not remaining[pc]:
                del remaining[pc]
    if remaining:
        fixed.update(_maximize(remaining, fixed_trials, base, rates))
    return fixed


def write_policy(path, policy):
    path.write_text(json.dumps(policy, sort_keys=True, indent=2) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile", type=Path,
                        help="oracle_lvp_windows.csv or a SPEC06 CI archive")
    parser.add_argument("output", type=Path, help="JSON file or CI policy directory")
    parser.add_argument("--min-window", type=int, choices=(32, 64, 128, 256),
                        default=32)
    parser.add_argument(
        "--match-512", action="store_true",
        help="Maximize coverage at W512 error and break rates using scipy.optimize.milp",
    )
    args = parser.parse_args()
    if args.match_512:
        try:
            from scipy.optimize import milp  # noqa: F401
        except ImportError:
            parser.error("--match-512 requires scipy.optimize.milp")
    select = match_512 if args.match_512 else choose
    if args.profile.is_file():
        counts = defaultdict(dict)
        read_profile(args.profile, counts)
        write_policy(args.output, select(counts, args.min_window))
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
        path = args.profile / "spec_all" / point
        if not (path / "completed").is_file():
            parser.error(f"Missing completed slice {point}")
        read_profile(path / "m5out/oracle_lvp_windows.csv", profiles[benchmark])
    policies = {b: select(counts, args.min_window)
                for b, counts in profiles.items()}
    args.output.mkdir(parents=True, exist_ok=True)
    for workload, benchmark in workloads.items():
        write_policy(args.output / (workload + ".json"), policies[benchmark])


if __name__ == "__main__":
    main()
