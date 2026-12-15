# SMT fairness baseline analysis

This tool reports baseline metrics, optional slowdown limits and dynamic progress.

| Scenario or comparison | Output |
| --- | --- |
| Full1 | Per-thread full-core IPC |
| SoloA | Per-thread dynamic-sharing solo IPC |
| SoloB | Per-thread SpMT solo IPC |
| PairA | `S_i^A`, `D_i^A`, `STP_A`, `F_min_A`, `D_max_A`, `U_A` |
| PairB | `S_i^B`, `D_i^B`, `STP_B`, `F_min_B`, `D_max_B`, `U_B` |
| PairA / Full1 | Per-thread `E_i^A` and aggregate efficiency |
| PairB / Full1 | Per-thread `E_i^B` and aggregate efficiency |
| SoloB / Full1 | Per-thread `PartitionCost_i` and aggregate partition cost |

`U` is the workbook maximum/minimum slowdown ratio:

```text
U = D_max / min(D_i)
```

`PartitionCost_i` is:

```text
PartitionCost_i = IPC_i^SoloB / IPC_i^Full1
```

It uses the existing gem5 per-thread committed instruction and CPU cycle
statistics. It also consumes the CPU's per-thread no-progress counters and
available ROB/LSQ, stall, borrow/donor, and queue-pressure statistics for
causal attribution.

## Manifest

Paths may be absolute or relative to the manifest file.
Each scenario may specify `config`; when omitted, `config.ini` beside the
stats file is used.

```json
{
  "pair": "gcc_200_4784__mcf_12253",
  "threads": [
    {
      "id": 0,
      "name": "gcc_200_4784",
      "full1": {"stats": "runs/full1-gcc/stats.txt", "tid": 0},
      "solo_a": {"stats": "runs/soloA-gcc/stats.txt", "tid": 0},
      "solo_b": {"stats": "runs/soloB-gcc/stats.txt", "tid": 0}
    },
    {
      "id": 1,
      "name": "mcf_12253",
      "full1": {"stats": "runs/full1-mcf/stats.txt", "tid": 0},
      "solo_a": {"stats": "runs/soloA-mcf/stats.txt", "tid": 0},
      "solo_b": {"stats": "runs/soloB-mcf/stats.txt", "tid": 0}
    }
  ],
  "pair_a": {"stats": "runs/pairA/stats.txt", "tids": [0, 1]},
  "pair_b": {"stats": "runs/pairB/stats.txt", "tids": [0, 1]},
  "measurement": {"mode": "fixed_work", "target_insts": 400000}
}
```

`tids` maps the two workloads to the hardware-thread indices in each pair
stats file. This supports both thread orderings and any Solo target-thread
placement.

For long-tail analysis, pass multiple pair objects in one manifest:

```json
{
  "pairs": [
    {"pair": "pair-1", "threads": ["..."], "pair_a": {}, "pair_b": {}},
    {"pair": "pair-2", "threads": ["..."], "pair_a": {}, "pair_b": {}}
  ]
}
```

The per-pair object has the same schema shown above. Percentiles and 95%
bootstrap confidence intervals are computed over the supplied pair metrics.
Pareto flags compare PairA STP, F_min, and PairA/Full1 efficiency.

## Maximum tolerable slowdown (optional)

Add this field to a single manifest or alongside `pairs` at the batch root:

```json
{
  "fairness": {
    "slowdown_limit": 1.5,
    "slowdown_thresholds": [1.1, 1.2, 1.5, 2.0, 2.5, 3.0]
  }
}
```

These are example thresholds, not hardware defaults. Without a limit the
legacy manifest needs no change. A sweep requires a limit; the optional
threshold list is sorted and deduplicated with the primary limit included.
Use positive finite numbers and the same settings for every pair in a batch.

The limit applies to observed IPC slowdown, not elapsed time to finish a
fixed instruction target. Mode A uses SoloA / PairA and B uses SoloB / PairB.
Full1 / PairA and Full1 / PairB are separate comparisons that also include
the cost of operating in the SMT mode. The two baselines are never pooled.

- `slowdown_limits.csv` contains four rows per pair at the primary limit.
  Slots 0 and 1 follow ascending hardware TID, with the mapped workloads.
  `violation_0` and `violation_1` are 1 only for D_i > limit. Either sets
  `pair_violation` to 1 (FAIL); equality passes. A tie leaves `worst_tid` empty.
  `margin = limit - d_max`; `excess = max(0, d_max / limit - 1)` is a fraction.
- `threshold_sweep.csv` counts each input pair once per mode, baseline and
  limit. `violation_rate = violated_pairs / valid_pairs` is a fraction.
  Invalid configurations and nonpositive baseline IPC fail analysis as
  before. No samples are silently dropped from the sweep.
- The same information appears in `results.json` (per-pair `slowdown_limits`
  and top-level `threshold_sweep`) and `fairness_report.md`.

Zero pair IPC with a valid baseline means unbounded slowdown and violates
every finite limit. Non-finite slowdown, margin, excess and U are represented
by JSON null, blank CSV cells and N/A in the report. The existing numerical
tail summaries omit undefined values; the sweep still counts the violation.

The limit criterion follows Ebrahimi et al., *Fairness via Source Throttling*,
ASPLOS 2010, section 3.4 and Figure 13 (doi:10.1145/1736020.1736058).
These are offline checks, not runtime throttling.

## Dynamic progress (optional)

Run both Pair configurations of `configs/example/smt_idealkmhv3.py` with
`--smt-progress-interval=10000` (add `--enable-spmt` for B). Sampling is
off by default. Each two-thread CPU streams a CSV named after the CPU, e.g.
`system.cpu.smt_progress.csv`, into the simulation output directory.
Solo runs only need their usual final ROI statistics.

Add the following settings to the manifest or batch root.

```json
{
  "fairness": {
    "slowdown_limit": 1.5,
    "progress": {
      "enabled": true,
      "interval_cycles": 10000,
      "baseline": "solo_roi_mean",
      "include_partial_window": false
    }
  }
}
```

The analyzer reads the last sample epoch and final stats block. A reset starts
a fresh epoch with window 0 at cycle 0. Dumping only refreshes the tail.
The analyzer checks the Pair CSV next to each stats file for contiguous
`[start_cycle, end_cycle)` windows and verifies that totals match core
`numCycles` and both `commit.instsCommitted` counters. The analysis interval
must be an integer multiple of `smtProgressInterval` in the Pair config.
Larger windows sum counts before computing ratios. Skipped idle cycles count
toward elapsed cycles. Each no-progress counter counts active cycles without
a commit for that TID.

- `progress_windows.csv` follows hardware TID order and labels both workloads.
  For each thread, `S = (window commits / window cycles) / Solo ROI IPC`,
  `D = 1 / S` and `P = cumulative commits / Solo ROI IPC`. A uses SoloA and
  B uses SoloB. Window fairness is `min(S) / max(S)`, with `U` its inverse.
  Cumulative fairness is `min(P) / max(P)`. The gap is `abs(P0 - P1)` in
  equivalent Solo cycles and `gap_norm` divides it by elapsed ROI cycles.
- `progress_summary.csv` reports per-mode means, percentiles and extremes.
  Cumulative metrics use the full ROI at analysis window boundaries, including
  the tail, so final fairness equals whole-ROI `1/U` when defined.
  Window distributions and violations only include windows with both threads
  active throughout. The partial tail is excluded by default. A window with
  one stalled thread has zero fairness. Two stalled threads count in
  `both_stalled_windows` and have undefined fairness. Both cases count in
  `zero_progress_windows` and exceed any finite slowdown limit. Unbounded
  slowdown participates in percentile ranking and displays as null or blank.
- `time_violation_rate` divides cycles with `D_max > slowdown_limit` by included
  cycles. Excluded and passing windows end a violation streak. Without a limit
  or eligible cycles both time metrics are undefined. Other metrics still work.
- The ten summary metrics also appear by mode in `summary.csv` and
  `long_tail.csv`. See `results.json` for all windows and `fairness_report.md`
  for highlights. With `measurement.target_insts`, `pair_metrics.csv` includes
  per-mode completion ratios and target flags. Any-thread termination is
  unchanged. Check the Solo sibling commit counts before interpreting the
  measured IPC slowdown as relative to an isolated workload.

## Existing statistics and configuration checks

The CPU exports these per-thread no-progress statistics used by the report:

- `system.cpu.noProgressCycles`
- `system.cpu.noProgressMaxCycles`
- `system.cpu.noProgressCurrentCycles`

Before computing metrics, the analyzer audits the PairA/PairB/SoloA/SoloB
configurations. Dynamic SMT must use dynamic ROB/LSQ policies, SpMT must use
partitioned ROB/LSQ policies, and both must share the same production
microarchitecture fields such as ROB, LSQ, width, and physical-register sizes.
Legacy SpMT data with shared LSQ policies is rejected.

## Usage

```sh
python3 util/xs_scripts/smt_fairness/analyze.py manifest.json \
  --output-dir smt-fairness-results
```

The tool writes:

- `pair_metrics.csv`: per-thread baseline, pair, slowdown and efficiency data.
- `summary.csv`: PairA/PairB STP, F_min, D_max and aggregate efficiency rows.
- `long_tail.csv`: mean, p95, p99, bootstrap interval and worst pair by metric.
- `causal_metrics.csv`: per-thread activity shares, ROB/LSQ pressure, stall,
  borrow/donor, no-progress and queue metadata.
- `results.json`: machine-readable complete result.
- `fairness_report.md`: pair metrics, Pareto flags, long-tail results and causal
  attribution tables.

## Tests

```sh
cd util/xs_scripts/smt_fairness
python3 -m unittest -v test_analyze.py
```
