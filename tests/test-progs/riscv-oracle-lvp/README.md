# Per-PC constant Oracle LVP

Use KMHV3 with single-core NEMU DiffTest. For the profiling run, add the
following options to a normal checkpoint command.

```sh
--oracle-lvp --oracle-lvp-classes=selective_constant --oracle-lvp-window-size=32
```

This is also the uniform W32 Oracle control. Strict constant windows at
32, 64, 128, 256 and 512 use the length of the committed equal-value run
visible at Rename. These windows always require all values to agree.
NEMU supplies the correct prediction on every selected instruction.

The separate `m5out/oracle_lvp_windows.csv` includes only retired scalar
loads. The W512 row counts the baseline. Each smaller row counts only extra
opportunities with a run length in `[window, 512)`. Sum `trials` only where
`selected=1` to reproduce `VPpredicted`. Rows for smaller windows overlap.
`wrong` counts a stale Rename value differing from the committed value.
`broken` counts windows that no longer qualify just after Commit. These two
counts can differ when multiple instances of one PC are in flight. A stats
reset clears counts and preserves committed history and in-flight snapshots.

Generate fixed policies from a completed SPEC06 CI archive. The script pools
all inputs and slices of each benchmark and writes a JSON map per workload.

```sh
python3 util/xs_scripts/select_constant_windows.py "$archive" strict32
python3 util/xs_scripts/select_constant_windows.py "$archive" strict128 --min-window 128
python3 util/xs_scripts/select_constant_windows.py "$archive" budget32 --match-512
```

The default policy takes the smallest allowed window with added trials and
zero failures on both measures. The optional `--match-512` policy needs
`scipy.optimize.milp`. It maximizes the added dynamic count subject to each
benchmark's W512 error and break rates on the profiling trace. A benchmark
without W512 trials uses the zero-failure policy.

To replay, add the following to a normal checkpoint command, replacing the
path with the chosen policy directory. All unlisted PCs use W512.

```sh
--oracle-lvp --oracle-lvp-classes=selective_constant --oracle-lvp-window-size=512 --oracle-lvp-pc-windows=/absolute/path/to/strict32
```

For a matched warmup, append `--oracle-lvp-pc-after-warmup` to the replay.
All PCs retain W512 until the statistics reset at `--warmup-insts-no-switch`.
The committed histories are preserved. In-flight loads keep their original
Rename decisions. By default the map applies throughout the simulation.

One CSV input and one JSON output file also work for standalone workloads.
Replay changes timing, so check `wrong` and `broken` again for the selected
rows. Policies trained on the evaluation slices use hindsight. Their scores
measure an ideal value supply with a fixed PC gate. They do not include
learning costs, table conflicts or recovery from wrong constant predictions.

Run the selector checks with `python3 tests/test-progs/riscv-oracle-lvp/test_windows.py`.
Run the full RISC-V regression with `bash tests/test-progs/riscv-oracle-lvp/run.sh`.

## Incremental stride experiment

Use the same single-core setup with the options below. Constant requires
512 identical committed scalar values per PC. A stride requires a nonzero
common difference across the last N register values (unsigned 64-bit
arithmetic, including floating-point bit patterns). Both gates use only
history visible at Rename. NEMU supplies the value even at a phase change.

```sh
--oracle-lvp --oracle-lvp-classes=constant_stride --oracle-lvp-window-size=128
```

N can be 3 or a power of two from 4 through 1024. Use 0 to profile all
stride windows while predicting only Constant. With a positive
`--warmup-insts-no-switch`, only Constant predicts until the warmup reset.
History and outstanding Rename decisions survive the reset.

In `oracle_lvp_stride.csv`, sum the selected rows to reproduce the retired
prediction count. Stride windows overlap each other but exclude Constant.
Each row reports the number of trials, those with an older in-flight load
at that PC, errors from adding the delta once, errors after accounting for
the number of intervening commits, and failures of the pattern after Commit.
The distance-adjusted estimate uses the count of retired same-PC instances
since Rename, including the current one. It estimates ideal tracking of
outstanding instances and never controls the prediction. A new nonzero
stride that already fills the window at Commit still qualifies as stride.

### Held-out stride replay

Generate a map per checkpoint from the W0 profiling archive. Each PC uses
the smallest permitted stride window with positive support, zero
distance-adjusted errors and zero pattern breaks in the other slices of
the same benchmark. A single-slice benchmark receives an empty map.

```sh
python3 util/xs_scripts/select_stride_windows.py "$archive" cv128 --min-window 128
```

Use these options to replay. The directory contains one
`<workload>_<point>.json` per slice. A single JSON file also works.
Unlisted PCs keep Constant 512 and have stride disabled.

```sh
--oracle-lvp --oracle-lvp-classes=constant_stride --oracle-lvp-window-size=0 --oracle-lvp-pc-windows=/absolute/path/to/cv128
```

A held-out map excludes the evaluation slice. It can still use other
slices of the same input, so the result measures cross-slice transfer.

### Perfect confidence experiments

Use `--oracle-lvp --oracle-lvp-classes=perfect_context --oracle-lvp-window-size=128`
with a positive `--warmup-insts-no-switch` shorter than the run (or zero for
no warmup). All three modes prioritize the W512 constant Oracle and use it
alone during warmup. Once the per-PC committed window fills, perfect_context
looks up the most recent successor of the last pair within the window.
It recursively applies the same table once per outstanding instance plus
one, abstaining on missing pairs. context_change additionally rejects final
candidates equal to the last committed value. perfect_stride always uses
two committed values and a nonzero delta, ignoring the window parameter.
Outstanding counts track the bound NEMU prefix and are checked at retirement.
NEMU gates candidates on exact equality. This assumes perfect confidence.

In `oracle_lvp_successor.csv`, base counts constant Oracle issues (hits
include any Oracle corrections). For same/change, trials count available
candidates before filtering, hits count exact matches, and issued counts
accepted predictions. Sum issued across all rows to check VPpredicted.

### Finite change-only context

Use `--enable-value-prediction --lvp-context-threshold=32` in kmhv3.
Zero (default) disables the extension. Values 1..512 count consecutive
identical outcomes in a direct-mapped transition entry. Constant has priority.
A 128-entry PC history and a 1024-entry table keyed by a hash of PC and
two committed values predict at Rename. A 16-bit tag admits aliasing.
Commit trains the saved Rename key on a Constant abstention, even when
the context prediction was withheld. No NEMU data gates predictions.
Table conflicts and normal VP redirects are modeled, extra lookup latency
and port contention are not. ContextLVP debug output lists committed values.

### Shared period Oracle (A)

In kmhv3 use `--oracle-lvp --oracle-lvp-classes=period_perfect`
with `--oracle-lvp-window-size=128 --oracle-lvp-period-matches=32`.
The window is a maximum lag, not a minimum history length. Each PC learns
one streak per lag 2..N on committed values. A mismatch resets that lag.
Require at least max(lag, matches) consecutive comparisons, prefer the
longest streak, then the shortest period. Rename indexes the last complete
cycle with the count of older bound loads of the same PC modulo the period.
The W512 constant Oracle takes priority and alone predicts during warmup.

* period_pattern supplies the true value for every eligible period.
* period_perfect only issues exact period candidates.
* period_change also rejects candidates equal to the last committed value.

Use oracle_lvp_successor.csv to distinguish base from same and change.
For pattern, issued can exceed hits when NEMU corrects a broken period.
The model has no table aliasing, port limits or additional lookup delay.

### Finite shared period predictor

In kmhv3 add `--enable-value-prediction --lvp-period-threshold=512`.
The default threshold zero leaves Constant unchanged. Configure
`--lvp-period-max=32 --lvp-period-entries=64` for a direct-mapped table
per thread. This extension and finite Context are mutually exclusive.
Every supported load trains at Commit, including Constant hits. The shortest
lag with max(threshold, lag) consecutive matches wins. Counters saturate and
reset on mismatches. Fetch uses the committed ring and the number of older
same-PC instances. Redirects undo younger entries. Constant takes priority.
There is no reference-value filtering. The model assumes exact in-flight
tracking and no extra read latency or port conflicts. Use periodIssued
and periodCorrect for the applied extension alone.

Add `--lvp-period-perfect` to a finite Periodic run with single-hart
DiffTest to measure perfect confidence. Fetch generates the usual candidates.
At Rename the shadow REF accepts only matching periodic candidates, leaving
Constant predictions and normal O3 recovery intact. Read the periodic counters
under `system.cpu.valuePred.periodSource`. Shadow serialization and wrong-path
abstention can also change timing, so the score delta includes those effects.

Use `--lvp-period-penalty=P` with real Periodic to enable 256 tagged PC
credit entries per thread. At Commit, each correct periodic candidate earns
one credit, each wrong one loses P, with saturation in [0, 2P-1]. Fetch
requires at least P credits. Suppressed candidates train too. Zero disables
the gate. Credit storage and lookup are modeled without extra timing.

For a matched timing control use `--lvp-period-shadow` instead of
`--lvp-period-perfect`. This runs the same shadow and keeps all original
predictions. Threshold zero gives a Constant-only shadow baseline.
