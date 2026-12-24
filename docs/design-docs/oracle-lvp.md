# Oracle load value prediction for KMHV3

Enable `--oracle-lvp` to make the architectural destination of each eligible
load available at rename. The default is off. Use Linux, a single RISC-V hart,
and the pinned NEMU DiffTest release. A checkpoint with an embedded restorer
can be run from the repository root with the following command.

```sh
export GCBV_REF_SO=$(python3 util/nemu_ref/resolve.py normal-dedup)
build/RISCV/gem5.opt --outdir=build/oracle-run configs/example/kmhv3.py \
    --generic-rv-cpt="$CHECKPOINT" --maxinsts=2000000 \
    --enable-difftest --enable-mem-dedup --oracle-lvp
```

For a raw binary, add `--raw-cpt`. With the pinned `normal` REF, omit
`--enable-mem-dedup`. The deduplicated REF expects 8 GiB. To reproduce the
SimpleMemory runs below, add `--mem-type=SimpleMemory`. Omit `--oracle-lvp`
for the baseline. The ordinary `--enable-value-prediction` option is mutually
exclusive with this mode.

## Scope and timing

The model covers ordinary scalar integer and floating-point loads with one
writable destination, including compressed forms. It excludes x0, vector
loads, LR/atomics, hypervisor loads, prefetches and strictly ordered device
reads. It uses the KMHV3 default of disabled load fusion. Trace mode, SpMT,
SMT, H checkpoints and multiple cores are outside this experiment.

The isolated reference follows the approach in `mdp-oracle-upperbound`
(`c8ad3fc95a`). The shadow starts at the first rename with its own memory
image, registers, CSRs and reservation state. With dedup enabled it starts
from a separate copy-on-write mapping of the checkpoint. Only the normal
DiffTest reference follows the retiring instruction stream.

Rename observes decoded instructions in order. A macro-op advances NEMU
once, and a fused pair advances it twice. A short deque binds dynamic
sequence numbers to functional steps. A PC mismatch stops prediction until
the divergent suffix is squashed. Squash rewinds the binding cursor and
reuses already executed steps, so stores are not executed twice. Commit
removes the retired prefix. The retained history scales with the in-flight
window. A trap or thread-context reset discards the trace and repairs the
shadow from the committed REF, including a full RAM scan on the host.

A bare/Sv39/Sv48 address check identifies external accesses. The shadow
waits at MMIO and counter reads whose results depend on gem5, then imports
the committed state. These events can stall rename. Normal load results
come directly from NEMU's post-instruction GPR or FPR, including extension
and NaN boxing. There is no extra predictor latency or port limit. Native
rename and dispatch expose the result to consumers. The actual load still
uses the ordinary LSQ, forwarding, cache, replay and exception paths.

An out-of-order read may observe an old value while a store is unresolved.
Writeback records the actual result before restoring the prediction for
consumers. LSQ recovery remains active. A differing value that reaches
commit, an unverified prediction, a missed eligible load or a retired
wrong-path binding terminates the run. The guarantee is checked against
architectural retirement. Squashed instructions have no retired result.

## Reading the results

Under `system.cpu.valuePred`, check that `VPcorrected == VPpredicted ==
eligibleLoads` with a nonzero denominator. `VPaccuracy` and
`eligibleCoverage` should both be 1. The existing `VPcoverage` denominator
also counts `mmioLoads` and `unsupportedLoads`. `issued` includes later
squashes. `transientMismatches` counts differences before recovery.
`system.cpu.commit.squashDueToValuePrediction` should be zero.

Run `tests/test-progs/riscv-oracle-lvp/run.sh` from the repository root for
the scalar, atomic-neighbor and trap tests. The script uses the pinned
normal-dedup REF by default and accepts a matching `GCBV_REF_SO` override.
It requires a RISC-V GNU cross compiler and checks program exit, expected
load counts and VP redirects.

On the 2026-12-22 build based on `51fda4fe25`, single-hart DiffTest with
SimpleMemory and a 2,000,000-instruction limit produced these results.

| SPEC06 slice | Eligible | Predicted correctly | Speculative differences | VP redirects |
| --- | ---: | ---: | ---: | ---: |
| gcc_200/1187 | 514,090 | 514,090 | 102 | 0 |
| mcf/11392 | 804,481 | 804,481 | 0 | 0 |
| bwaves/270 | 595,958 | 595,958 | 0 | 0 |

CoreMark at 200,000 instructions had 33,810 eligible loads and 38 MMIO
reads. The 100,000-instruction off-mode run matched the original build on
all 9,657 compared `sim*` and `system.*` statistic values. With DRAMsim3,
gcc_200/1187 at 200,000 instructions had 50,231 correct predictions out
of 50,231 eligible loads. These runs do not establish coverage of every
workload or every privileged execution environment.

## Sample mode

Pass `--oracle-lvp-sample` to kmhv3.py on its own. It is mutually exclusive
with `--oracle-lvp` and `--enable-value-prediction`. It keeps the usual DiffTest
settings, never starts the private NEMU, and never supplies values to consumers.
`--oracle-lvp-window-size=128` sets the per-PC committed history length (min 4).

Each stats dump replaces `oracle_lvp_sample.csv` under the gem5 output directory.
Stats reset clears counters and retains history. The final dump therefore
covers the measurement interval in a warmup + measurement run. Rows are sorted
by descending eligible scalar load commits, then ascending PC. `samples` counts
committed loads whose PC had a full window at Rename. Rates are blank without
samples. Wrong-path instances never train the window or contribute to counts.

Each pattern contributes two percentages. `match_pct`
averages the window score seen at Rename. `next_pct` counts how often the
candidate saved at Rename matched the actual value at Commit. The five
single-value patterns use all samples, regardless of their scores. Older in-flight instances are invisible to the window.
A stride of +1 can score 100% but miss when the last committed value is
several iterations behind. All comparisons use architectural register bits.

| Pattern | Window score | Next candidate |
| --- | --- | --- |
| constant | Equal adjacent pairs | Last value |
| stride | Triples with equal nonzero deltas | Last value plus latest delta, zero delta counts as a miss |
| periodic | Best lag agreement for periods 2 through min(8, window/2), shorter wins ties | Value one chosen period back |
| dominant | Fraction occupied by the most frequent value | Most frequent value |
| context | Fraction of triples repeating the last successor of the same ordered pair | Last successor of the latest pair, missing context counts as a miss |
| low_cardinality | Fraction of windows containing at most four distinct values | Among those windows, fraction whose next value belongs to that set |
| unknown | Fraction of windows where every known score is below the cutoff | Among those windows, fraction where all known candidates miss |

Frequency ties prefer larger unsigned values. A repeated context needs a
previous occurrence in the window to score a match. The two conditional
next rates are blank if no window qualified. Low cardinality replaces the
old top4 columns. Its per-window score is 0 or 1. A fifth distinct value
disqualifies the window even if the four most frequent values dominate it.
With a window of four every full window qualifies as low cardinality.

Only unknown classification uses `--oracle-lvp-unknown-threshold=0.95`
(range 0 exclusive to 1 inclusive). It tests the six scores at Rename.
Its next rate checks every available candidate, even below the cutoff.
Unknown measures unexplained outcomes under these rules. It cannot prove
that a PC is unpredictable. Cold windows are excluded from all seven rates.

Updates track a bounded set of lags and maintain frequency ranks in
O(log window) time. Storage is proportional to the total retained history
across PCs plus in-flight snapshots.
