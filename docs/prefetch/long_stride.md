# Configurable long-stride bias

`XSStridePrefetcher.enable_long_stride` controls the per-entry preference for
long strides. The prefetcher parameter defaults to `True`, preserving the
existing filtering policy. Both XSComposite profiles set their stride
sub-prefetcher to `False` in `_configure_xs_composite_default` and
`_configure_xs_composite_kmh_align` in `configs/common/PrefetcherConfig.py`.
This covers the normal profile and configurations using `kmh_align`, including
`kmhv3.py`, `kmhv2.py`, and `cliff.py`. An explicit `--param` can override this
default.
Newly allocated PCs reset `longStride` to its initial value of 7 so they do not
inherit the previous occupant's bias. The reset fixes entry reuse independently
of the switch.

With the default `short_stride_thres=512`, a larger observed address delta
saturates the 4-bit counter to 15. Other eligible observations decrement it.
When the updated counter exceeds half saturation, smaller deltas are ignored
without updating the last address, learned stride, or confidence. A separate
early check also ignores sub-cache-line deltas when the bias is high.

Setting `enable_long_stride=False` disables both bias-dependent filters and
counter training. It leaves zero-delta suppression, repeated sub-line request
suppression, and the existing learned-stride matching rules in place. This
switch does not disable the stride prefetcher or change its table capacity,
confidence policy, or prefetch distances. Setting only `short_stride_thres=0`
is not an equivalent way to disable every use of the bias counter.

For the L1 stride sub-prefetcher used by `kmhv3.py`, explicitly enable the
policy or retain the disabled default with:

```text
--param 'system.cpu[0].dcache.prefetcher.sstride.enable_long_stride=True'
--param 'system.cpu[0].dcache.prefetcher.sstride.enable_long_stride=False'
```

Use the same binary, checkpoints, reference model, warmup and measurement
lengths for both settings. Compare complete SimPoint-weighted benchmark scores;
individual slice changes or arithmetic-mean IPC are not suite scores.

This is an option for the gem5 model's existing policy. It does not imply
equivalence to the current XiangShan RTL stride learner.
