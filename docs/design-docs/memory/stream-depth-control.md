# Optional stream depth feedback and fixed-first trials

The XS composite prefetcher can adapt its L1 stream lookahead using the
outcomes observed by the parent L1 cache. Both new modes are disabled by
default. KMHV3 continues to use `xs_stream_depth = 64` unless overridden.
The fixed depth is in cache blocks, not bytes or requests per trigger.

## Configuration

Configure `system.cpu[0].dcache.prefetcher.xsstream` with the existing
`--param` mechanism, or set the same fields on `prefetcher.xsstream` in a
Python profile before instantiation.

| Mode | `enable_feedback_depth` | `enable_depth_trial` |
| --- | --- | --- |
| Fixed (default) | `False` | `False` |
| Direct feedback | `True` | `False` |
| Fixed-first trial and fallback | `True` | `True` |

To start at 32 blocks and trial 16 while retaining 32 as the fallback:

```sh
build/RISCV/gem5.opt configs/example/kmhv3.py \
    --generic-rv-cpt=/path/to/checkpoint.zstd \
    --param=system.cpu[0].dcache.prefetcher.xsstream.xs_stream_depth=32 \
    --param=system.cpu[0].dcache.prefetcher.xsstream.enable_feedback_depth=True \
    --param=system.cpu[0].dcache.prefetcher.xsstream.enable_depth_trial=True \
    --param=system.cpu[0].dcache.prefetcher.xsstream.stream_depth_min=16 \
    --param=system.cpu[0].dcache.prefetcher.xsstream.stream_depth_max=32 \
    --param=system.cpu[0].dcache.prefetcher.xsstream.stream_depth_confirm_windows=4 \
    --param=system.cpu[0].dcache.prefetcher.xsstream.stream_depth_cooldown_windows=2
```

For fixed32, set only `xs_stream_depth=32`. Turning both enable flags off
restores fixed operation at the configured initial depth. Trial mode requires
feedback mode and cannot be combined with the older `enable_auto_depth`.
These are startup parameters; the trial selector can fall back during execution.

## Feedback and bounds

The controller is per stream-prefetcher instance. Each feedback window spans
4096 L1 demand accesses by default. Timely uses, unused evictions, demand-late
matches and dequeues are attributed only to `SStream`. A late demand confirms
the predicted address, so matched quality uses `(useful + late) /
(useful + late + unused)`, rather than treating late matches as unused.
Repeated demand merges into an existing demand MSHR do not count as new late
matches. Store-stream outcomes do not vote, although the selected L1 depth is
also used for the existing store-stream address calculation.

The original cache-access metadata is captured before the ROB-ordered training
buffer and restored at dequeue. This preserves the event's source, late and
repeat flags across deferred training. Observation is separate from predictor
routing: buffered MSHR metadata must not start suppressing the composite PHT
path as a side effect of collecting feedback. The unbuffered routing policy
and the existing PFQ routing remain unchanged.

| Feedback parameter | Default | Meaning |
| --- | ---: | --- |
| `stream_depth_min`, `stream_depth_max` | 16, 128 | Power-of-two depth bounds |
| `stream_depth_window` | 4096 | L1 demand accesses per window |
| `stream_depth_min_samples` | 128 | Minimum resolved outcomes |
| `stream_depth_low_useful_pct` | 40 | Shrink below this matched quality |
| `stream_depth_high_useful_pct` | 75 | Quality required to grow |
| `stream_depth_late_pct` | 20 | Grow when this share of matches is late |
| `stream_depth_confirm_windows` | 2 | Consecutive votes before a change |
| `stream_depth_cooldown_windows` | 1 | Ignore votes after a proposal change |
| `stream_depth_shrink_timely` | `False` | Optional timely-shrink exploration |
| `stream_depth_timely_pct` | 2 | Maximum late share for timely shrinking |
| `stream_depth_fallback_reversals` | 0 | Lock fixed after this many reversals; 0 disables |
| `stream_depth_fallback_low_quality` | 0 | Lock fixed after this many poor windows; 0 disables |
| `stream_depth_fallback_window` | 64 | Interval for reversal history |

Updates halve or double the proposal within its bounds. Initial depth and bounds
must be powers of two in [1, 512], with the initial depth inside the bounds.
L2/L3 lookahead is independent of the selected L1 depth. When their explicit
depth is zero, feedback mode derives it from the initial depth; fixed/legacy
modes retain their previous behavior.

## Fixed-first selection

The feedback controller keeps learning a shadow proposal while the selector
starts at the fixed initial depth. The fixed and proposed depths coexist as
control state; they do not issue two simultaneous streams or maintain two
counterfactual caches.

1. Measure fixed-depth windows while a distinct shadow proposal is stable.
2. Trial that proposal after discarding transition windows.
3. Abort early if average trial elapsed ticks exceed the prior fixed reference
   by the loss threshold. At least two measured windows are required, unless
   the configured phase is only one window.
4. Otherwise return to fixed depth and measure a second reference. Accept only
   if trial elapsed ticks improve on **both** references by the gain margin and
   demand misses stay within tolerance of both references.
5. An accepted depth has a bounded lease, then returns to fixed for rechecking.
   After the configured number of total rejections, lock to the initial depth.
   The original controller's explicit fallback can also force this lock.

| Trial parameter | Default | Meaning |
| --- | ---: | --- |
| `stream_depth_trial_windows` | 8 | Measured windows per phase |
| `stream_depth_trial_settle` | 2 | Discarded windows after switches |
| `stream_depth_trial_gain_pct` | 1 | Required elapsed-time improvement |
| `stream_depth_trial_loss_pct` | 5 | Early-abort elapsed-time regression |
| `stream_depth_trial_miss_tolerance_pct` | 2 | Allowed demand-miss growth |
| `stream_depth_trial_max_rejects` | 2 | Rejections before fixed lock |
| `stream_depth_trial_hold_windows` | 64 | Accepted-depth lease |

Equal-demand elapsed time and misses are online proxies, not an offline IPC
oracle. Workload phase changes, different demand densities and cache outcomes
that cross windows can bias the comparison. Fixed references and settling
reduce this problem but cannot guarantee regression-free selection. Lockout
can lose later benefits. Model state survives statistics resets.

Hot-path work is O(1) per demand/outcome, with O(1) window decisions and bounded
counter state. The feature adds no prefetch issue bandwidth, queue capacity,
secondary requests or changes to stream activation/region mapping.

## Observability and validation

`xsstream.depthFeedback` contains event counts, depth histograms and selection
counts. Use `--debug-flags=XsStreamDepth` before the config script to log every
completed window and selector transition (`fixed`, `proposal`, actual old/new
depth, elapsed ticks, misses and rejection count). `PrefetchTrainMetadata`
logs capture/restore pairs for deferred-training audits.

Build and run the policy tests:

```sh
scons build/RISCV/mem/cache/prefetch/stream_depth.test.opt --gold-linker -j8
build/RISCV/mem/cache/prefetch/stream_depth.test.opt
```

Controller tests cover sample sufficiency, consecutive votes, cooldown,
late-match accounting, bounded changes, persistent fallback, fixed startup,
trial acceptance/rejection, settling, lease expiry and lockout. A disabled-mode
simulation comparison should use the same mainline commit, checkpoint, warmup,
ROI and configuration, excluding host-time and newly added feedback statistics.
