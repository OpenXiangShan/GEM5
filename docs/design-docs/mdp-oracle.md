# MDP oracle upper bounds

`configs/example/kmhv3.py --mdp-oracle=MODE` selects a memory-dependence
upper-bound experiment. The default is `off`.

| Mode | Scheduling behavior |
| --- | --- |
| `off` | Preserve the configured native MDP and value predictor. |
| `no_mdp` | Remove predicted MDP waits; retain barriers and LSQ recovery. |
| `ss_oracle_filter` | Remove native StoreSet waits only when the oracle proves there is no older overlapping store. |
| `oracle_wait` | Replace known dependencies with the youngest overlapping store; otherwise retain native prediction. |
| `oracle_smb` | Add early value bypass from the true store's ready source register or SQ data when it fully covers the load. |

Enabled modes replace `cpu.valuePred`, including an explicitly enabled ordinary
value predictor. Use a single hart, normal NEMU DiffTest, and a REF built with
the pinned `util/nemu_ref` configuration supporting verified memory attachment
and `isa_mmu_tlb_flush`. Keep the KMHV3 defaults that disable load fusion and
PHAST. This experiment does not support fused loads or vector/atomic bypasses.

For a checkpoint slice with an embedded restorer:

```sh
build/RISCV/gem5.fast --outdir=m5out-oracle configs/example/kmhv3.py \
    --generic-rv-cpt="$CHECKPOINT" --enable-difftest --enable-mem-dedup \
    --difftest-ref-so="$GCBV_REF_SO" --mdp-oracle=oracle_smb \
    --maxinsts=2000000
```

The oracle initializes an isolated NEMU instance from the committed reference's
registers, CSRs, microarchitectural state and memory. Its anonymous private
memory receives a read-only snapshot of the main REF; lookahead never executes
or writes through that main REF. Physical addresses come from pre-execution
GPRs and bare/Sv39/Sv48 translation. Unsupported addresses remain unknown.

Fetch binds dynamic instructions to a functional trace. Squash rewinds the
trace cursor and bindings while retaining the already executed private trace.
A PC mismatch suspends annotation; unmatched retirement requests a fresh
snapshot and rebinds the live instruction prefix. Retirement validates known
addresses. Dependency queries scan only older live SQ entries and fall back
to native scheduling if any required address is unknown.

SMB uses the native late value-prediction writeback and recovery path. Normal
load execution still verifies the supplied value and performs memory-order
checks. Partial overlaps retain waiting without bypass. Oracle statistics
separate address/dependency coverage, residual RAW violations, speculative
bypasses and correct bypasses in the retired true-RAW cohort.

With `off`, no Oracle object, records, private REF, memory snapshot or SQ scan
is created. Integration hooks retain nullable checks, and ordinary value
prediction incurs Oracle type checks; strictly zero host execution overhead
is not claimed. Simulated timing and native predictor behavior remain intact.

Build the helper tests with
`scons build/RISCV/cpu/valuepred/oracle_mdp.test.opt --unit-test -j20` and run
that executable. It checks byte overlap, full coverage and scalar load
extension/FP boxing. Checkpoint DiffTest runs are also required to exercise
trajectory matching, dependency waits and bypass recovery.
