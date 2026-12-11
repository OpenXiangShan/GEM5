# MDP oracle upper bounds

`configs/example/kmhv3.py --mdp-oracle=MODE` selects a memory-dependence
upper-bound experiment. The default is `off`; the same binary supports every
mode. Select the mode when constructing the simulation.

| Mode | Scheduling behavior |
| --- | --- |
| `off` | Preserve the configured native MDP and value predictor. |
| `no_mdp` | Remove predicted MDP waits; retain barriers and LSQ recovery. |
| `ss_oracle_filter` | Remove native StoreSet waits only when the oracle proves there is no older overlapping store. |
| `oracle_wait` | Replace known dependencies with the youngest overlapping store; otherwise retain native prediction. |
| `oracle_smb` | Add early value bypass from the true store's ready source register or SQ data when it fully covers the load. |

The implementation is an optional O3 SimObject in `src/cpu/o3/mdp/`. It plugs
into the existing `cpu.valuePred` slot to reuse late writeback and recovery.
Enabled modes replace that slot, including an explicitly enabled ordinary
value predictor. Use one CPU with one hart, normal NEMU DiffTest, and a REF
built with the pinned `util/nemu_ref` configuration supporting verified memory attachment
and `isa_mmu_tlb_flush`. Keep the KMHV3 defaults that disable load fusion and
PHAST. This experiment does not support fused loads or vector/atomic bypasses.

For a checkpoint slice with an embedded restorer:

```sh
build/RISCV/gem5.fast --outdir=m5out-oracle configs/example/kmhv3.py \
    --generic-rv-cpt="$CHECKPOINT" --enable-difftest --enable-mem-dedup \
    --difftest-ref-so="$GCBV_REF_SO" --mdp-oracle=oracle_smb \
    --maxinsts=2000000
```

Use `--mdp-oracle=off` to return to the native configuration. In a custom O3
configuration with the same prerequisites, attach the module directly:

```python
from m5.objects import OracleMDP

cpu.valuePred = OracleMDP(mode="oracle_wait")
```

The four enabled modes are validated by the `MDPOracleMode` SimObject enum.
`off` means leaving `cpu.valuePred` as configured; it is not an Oracle mode.

## Implementation and integration

`OracleMDP.py` defines the configuration; its local `SConscript` registers the
SimObject and implementation. `oracle_mdp.hh` declares the O3 hooks and keeps
records, policies, counters and trace state private. `oracle_mdp.cc` owns address
lookahead, dependency selection, byte overlap/coverage, scalar value conversion
and SMB policy. Ordinary value predictors require no Oracle-specific changes.

`CPU` identifies the optional Oracle once, before constructing its pipeline
stages, and exposes a nullable `getMdpOracle()`. Pipeline callers only supply
their existing state at these integration points:

| Caller / hook | Purpose and ordering |
| --- | --- |
| Fetch / `annotate` | Bind each fetched instruction after ordinary fetch-time value prediction. |
| MemDepUnit / `adjustPrediction` | Adjust the native producer list before installing dependencies; preserve load barriers. |
| LSQ store insertion / `insertStore` | Capture the renamed data source after allocating the SQ entry. |
| LSQ tick / `tick` | Try SMB after advancing load/store pipes, through native late prediction. |
| LSQ load / `prepareLoad` | Validate addresses and filter false StoreSet waits before forwarding/cache access. |
| LSQ store / `validateAddress` | Validate the executing store address. |
| LSQ / `notifyViolation`, `recordReplay` | Account for native RAW violations and address-wait replays. |
| IEW / `verify` | Compare applied bypasses with executed load values. |
| Commit / `retire` | Validate retiring addresses and request trace resynchronization when needed. |

Native VP callbacks handle squash, late prediction and retired-load feedback.
`DynInst::vpRecord` owns each private Oracle record; no new per-instruction
field is needed. The module has friend access to LSQ queues for the SMB scan,
so queue access and bypass policy stay together without extra queue wrappers.
The scheduler only exposes existing register readiness through `regValueReady`.

## Address and value semantics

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
is created. Integration hooks retain nullable checks; Oracle type detection
runs once during CPU construction. Simulated timing and native predictor
behavior remain intact.

## Validation

Build with the normal gem5 entry point, for example
`scons build/RISCV/gem5.opt --linker=gold -j20`. Run the same checkpoint and
random seed through all five modes with DiffTest enabled. For a refactor,
compare `simTicks`, `simInsts`, `simOps`, CPU cycles and the
`system.cpu.valuePred.*` counters against the previous binary. Also compare
`off` against the native baseline. Nonzero `suppressed`, `exactWaits` and
`committedBypasses` demonstrate that the corresponding enabled paths ran.

Known retiring address mismatches are fatal; `addressMismatches` also includes
transient speculative operands and need not be zero. Inspect
`valueMismatches` and the coverage counters when interpreting SMB results.

Validated on 2026-12-11 with
`scons build/RISCV/gem5.fast --with-lto --linker=gold -j20`, seed 1,
the `gcc_200/5108` SPEC06 checkpoint, 100,000 warmup instructions and a
2,000,000-instruction limit. All five modes completed with DiffTest enabled.
Every `sim*` and `system.*` statistic matched the pre-refactor binary
(`23bfcb4a9a`): 14,474 to 15,048 statistics per mode. Off-mode ticks,
instructions, operations and CPU cycles also matched the native `3a4f35df5d`
baseline. The filter suppressed 1,604 predictions; oracle wait assigned 76,794
exact waits; SMB produced 74,332 correct retired bypasses with zero value
mismatches.
