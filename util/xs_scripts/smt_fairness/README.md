# SMT fairness baseline analysis

This tool implements only the currently approved SMT fairness framework rows:

| Scenario or comparison | Output |
| --- | --- |
| Full1 | Per-thread full-core IPC |
| SoloA | Per-thread dynamic-sharing solo IPC |
| SoloB | Per-thread SpMT solo IPC |
| PairA | `S_i^A`, `D_i^A`, `STP_A`, `F_min_A`, `D_max_A` |
| PairB | `S_i^B`, `D_i^B`, `STP_B`, `F_min_B`, `D_max_B` |
| PairA / Full1 | Per-thread `E_i^A` and aggregate efficiency |
| PairB / Full1 | Per-thread `E_i^B` and aggregate efficiency |
| SoloB / Full1 | Per-thread `P_i^B` and aggregate partition cost |

It uses the existing gem5 per-thread committed instruction and CPU cycle
statistics. It does not add or analyze resource shares, stalls, borrow/donor
state, queue occupancy, no-progress intervals, tail percentiles, or the other
metrics in the spreadsheet's metric dictionary.

## Manifest

Paths may be absolute or relative to the manifest file.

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
  "pair_b": {"stats": "runs/pairB/stats.txt", "tids": [0, 1]}
}
```

`tids` maps the two workloads to the hardware-thread indices in each pair
stats file. This supports both thread orderings and any Solo target-thread
placement.

## Usage

```sh
python3 util/xs_scripts/smt_fairness/analyze.py manifest.json \
  --output-dir smt-fairness-results
```

The tool writes:

- `pair_metrics.csv`: per-thread baseline, pair, slowdown and efficiency data.
- `summary.csv`: PairA/PairB STP, F_min, D_max and aggregate efficiency rows.
- `results.json`: machine-readable complete result.
- `fairness_report.md`: review-oriented tables.

## Tests

```sh
cd util/xs_scripts/smt_fairness
python3 -m unittest -v test_analyze.py
```
