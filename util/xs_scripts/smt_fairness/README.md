# SMT fairness baseline analysis

This tool implements only the currently approved SMT fairness framework rows:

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
