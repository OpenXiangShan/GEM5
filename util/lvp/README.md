# Scalar load path experiments

Use single-core KMHV3 and an optimized build with tracing enabled. The scripts
use local SPEC06 GCC16, SPEC17 rate GCC16 and SPEC26 rate GCC15 checkpoints.
They select the requested SimPoint rank separately for every non-specrand
input. Use separate directories per configuration and build.

```bash
export GCBV_REF_SO=$(python3 util/nemu_ref/resolve.py normal-dedup)
d=build/lvp-ci/mining
mkdir -p "$d"
g++ -O3 -std=c++17 util/lvp/replay.cc -o "$d/replay"
python3 util/lvp/collect.py "$d/ref3" --rank 3 -j 8
python3 util/lvp/collect.py "$d/test3" --rank 3 -j 8 --extra \
    --lvp-path-threshold=2048 --lvp-path-associative
python3 util/lvp/replay.py "$d/ref3"
python3 util/lvp/report.py "$d/ref3"
python3 util/lvp/compare.py "$d/ref3" "$d/test3"
```

The two 2M-instruction intervals cover warmup and measurement. Counters and
values are for supported committed scalar loads only. LVPCommit writes Fetch
tick, Commit tick, PC, virtual address, actual register value, applied flag and
predicted register value. Ticks and flag are decimal. The remaining fields
are hexadecimal. A debug stream can also contain unrelated simulator messages.
Trace replay verifies load counts, applied counts and correct counts against
the second statistics block. Commit runs before Fetch in the same CPU tick.
Predictions train only after retirement. Replay omits squashed instructions,
keeps timing fixed and cannot measure the effects of changed speculation.

PC.csv and 分类.csv classify the measurement window per input, slice and PC.
Classification uses fewer than 128 observations for the sparse group.
Remaining labels in priority order use one value, 95% nonzero repeated
deltas, 99% lag matches with less than 95% adjacent equality, 95% modal
frequency, 95% adjacent equality, up to eight values, 95% distinct values,
and mixed. Lag search uses 2 through min(32, floor(n/2)). These descriptive
labels use the whole window and never control predictions.

The separate opportunity label prioritizes existing coverage of at least
90% at 99.9% accuracy. Otherwise check two-way paths, direct paths, value
context and actual address in that order. Require at least 128 extra
predictions, 5% of that PC's loads and 99.9% observed accuracy. Remaining
PCs with any baseline predictions are marked partial, others unresolved.
A label describes observed samples only. A PC may support multiple models.

回放.csv aggregates dynamic loads. base0 measures actual baseline decisions,
const0 approximates the standalone constant table. Other models only issue on
baseline misses. Their coverages overlap. addr uses the current effective
address and 65536 entries for diagnosis. pathaddr and strideaddr try to
predict the address. fold321024 uses a 32-load PC history, threshold 1024.
assoc2048 uses two ways, 16-load history and threshold 2048. Each has 1024
total entries. Replacements age the survivor by one down to one. Confidence
counts matching values up to 4096 for the two-way experiment. The implementation
keeps a 64-bit history checkpoint per in-flight load and rolls back on squash.
The hash, lookup latency, read ports, and rollback storage need RTL evaluation.

对照.csv compares matched slices with actual O3 recovery. Speed is the geometric
mean of per-input baseline cycles divided by test cycles. It is sensitive to
short-window memory timing. No SPEC reference weights are applied.

After replaying and reporting all the baseline directories, run
`python3 util/lvp/stability.py "$d/ref1" "$d/ref2" "$d/ref3"`.
It groups by suite, input and virtual PC. The consistency label compares
only windows containing at least 128 instances. Check the number of
qualifying windows before interpreting a label as persistent.
