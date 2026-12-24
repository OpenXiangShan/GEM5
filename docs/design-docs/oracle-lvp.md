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

## Pattern sampling and selective prediction

Use `--oracle-lvp-sample` for statistics only. It never starts a private NEMU
or supplies values to consumers. Use `--oracle-lvp --oracle-lvp-classes=constant,stride`
to issue NEMU values when any enabled class matches at Rename. Omitting the
class list preserves full Oracle behavior. All three modes are mutually
exclusive with the normal value predictor.

The window holds the last `--oracle-lvp-window-size` committed scalar loads
per PC (default 128, minimum 4). A full window is required. Every eligible
commit trains the window, including filtered loads. Squashed loads leave no
history. A stats reset preserves the window and in-flight Rename snapshots.
The shadow advances on the whole architectural stream in selective mode.

Each Rename saves the per-class scores and membership mask before consulting
NEMU. A score at least `--oracle-lvp-threshold` (default 0.95, range (0, 1])
qualifies. The old spelling `--oracle-lvp-unknown-threshold` is an alias.
The threshold applies to all scored classes. Classes can overlap.

| Pattern | Window score |
| --- | --- |
| constant | Fraction of equal adjacent pairs |
| stride | Fraction of triples with equal nonzero deltas |
| periodic | Highest lag agreement for lags 2 to min(8, window/2) |
| dominant | Share of the most frequent value |
| context | Fraction of triples repeating the last successor of the same ordered pair |
| low_cardinality | One if there are at most four distinct values, zero otherwise |
| unknown | One if none of the six known classes qualify, zero otherwise |

Each stats dump replaces `oracle_lvp_sample.csv`. Rows are sorted by descending
eligible commits and ascending PC. The CSV layout is unchanged.

* `samples` counts committed loads with a full window at Rename.
* `*_match_pct` averages the Rename score over all samples.
* `*_next_pct` measures class retention. Among samples belonging to that class
  at Rename, it reports the percentage still in that class after appending
  the actual committed value and evicting the oldest. A zero denominator
  leaves the field blank. All classes are measured independently, even when
  the Oracle only issues values for a subset.

This replaces the previous candidate-value accuracy metric. Older same-PC
instructions may commit between the two observations. The check compares the
class at both endpoints. A changing stride or period can still qualify if the
score stays above threshold. A class loss counts as a failed pattern trial
even if NEMU supplied the correct value. Only a real Oracle value mismatch
causes a fatal error. Use VPpredicted and VPcorrected for issued-value accuracy.

## Last-value experiment

Use `--oracle-lvp --oracle-lvp-classes=last_value` alone to measure perfect
confidence for a single candidate per PC. At Rename, the last committed
eligible value must exist and equal the private REF result. A cold PC or
a different result means abstention. Commit trains every eligible load.
This mode bypasses window thresholds and sampling. The PC table is unbounded.
The result estimates the benefit of predicting every correct last value
under this timing model. It does not optimize which correct predictions
to issue. The regular Constant predictor reads its table earlier at Fetch.
