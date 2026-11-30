# Directed Sv39 L1 DTLB tests

These freestanding full system workloads use 4 KiB pages with A/D bits preset.
They set up the page tables and data in M mode, then run the test in S mode.
No Linux image, checkpoint restorer, or AbstractMachine tree is required.
A checked result is required before the program executes the XS success trap.

| Scenario | Workload |
| --- | --- |
| `same-page` | Store and load use different lines in the same page. Use this to expose timely store→load refills without forwarding store data. |
| `disjoint` | Store and load use equal, nonoverlapping page streams. No store page has a later demand load. |
| `pollution` | Seed a hot load set, then stream through write-only pages while revisiting the hot set. |
| `remap` | Populate both access paths, change a leaf and execute a targeted `sfence.vma`; check post-fence load and store see the new page. Check precise load/store page faults and verify that a store-filled user page still faults on a supervisor load when `sstatus.SUM` is cleared. |

Build `build/RISCV/gem5.opt` from the same source as the configuration. Run
from the repository root with a RISC-V Linux cross toolchain:

```sh
for scenario in same-page disjoint pollution remap; do
  python3 util/xs_scripts/dtlb_micro/run.py "$scenario" \
    --outdir "/tmp/dtlb-$scenario-off" --pages 64 --stride-pages 8 -- \
    --l1-load-tlb-size=48 --l1-store-tlb-size=48 \
    --l1-store-to-load-refill=off
done

python3 util/xs_scripts/dtlb_micro/run.py same-page \
  --outdir /tmp/dtlb-same-always --pages 64 --stride-pages 8 \
  --no-difftest --reset-stats -- \
  --l1-load-tlb-size=48 --l1-store-tlb-size=48 \
  --l1-store-to-load-refill=always
```

The runner enables difftest by default. It uses `GCBV_REF_SO` if set and
otherwise the standard CI reference, with `--ref` as an override. For paired
performance runs use `--no-difftest --reset-stats` on **both** configurations.
The reset marker immediately precedes the stream and excludes page setup and
hot-set seeding. The reference used for validation cannot execute that gem5
marker. The runner saves command lines, the image, the simulator log and the
complete stats in the requested output directory. Use distinct directories
for separate configurations.

Sweep `--pages` around a bank's capacity. `--stride-pages 8` spaces adjacent
translations by a leaf PTE cache line, so the first pass exposes more page walks.
Later rounds can hit in L2 when the working set exceeds L1 but fits L2. Use
`--l1-store-to-load-source=ptw` or `=l2` to attribute the refill path. The
`--gap` setting adds that many pairs of dependent ALU instructions between
the fence and the load. `--overlap` omits the fence to expose out-of-order
translation and simultaneous refill opportunities. Determine the actual
separation from simulator timing. `--hot-pages` and
`--rounds` control hot-set size and repeat count. Cache prefetching is disabled
for these directed tests and the page offsets rotate across cache sets. Add
`--compression` to use the KMHV3 default L1 compression settings.

## SPEC06 capacity and refill experiment

In `manual-perf.yml`, use `kmhv3.py`, profile
`spec06-rva23-novec-gcc16-0.3c`, and filter `omnetpp_18492`. Pin the same
tested commit for all eight runs. Set the common configuration arguments to

```text
--disable-l1-direct-compression --warmup-insts-no-switch=20000000 --maxinsts=40000000 --l1-store-to-load-source=both --l1-store-to-load-timing=limited
```

Append `--l1-load-tlb-size=L --l1-store-tlb-size=S --l1-store-to-load-refill=P`
with each combination of L in {48, 64}, S in {32, 48}, and P in {off, always}.
For each archive check the selected point, effective DTLB parameters in
`m5out/config.ini`, and both instruction windows in `m5out/stats.txt`.
Compute each split's refill benefit as `100 * (CPI_off - CPI_always) / CPI_off`,
using cycles per committed instruction from the measurement window. Compare
this benefit at fixed load size to isolate the store-size effect, and at fixed
store size to isolate the load-size effect. Only 48/48 and 64/32 have the same
total capacity.

### Isolating the source of the store translation

Keep the load bank at 48 entries. For each store size (48, 32), run once with
only L2 leaf returns eligible for the extra write, and once with only completed
page walks eligible. Both types of return still serve ordinary demand misses.
Generate the exact manual-perf JSON for a single run from the repo root:

```sh
python3 util/xs_scripts/dtlb_micro/source_ablation.py "$(git rev-parse HEAD)" 48 l2
```

The generator only prints inputs. To dispatch, pass that JSON on stdin to
`gh workflow run manual-perf.yml --repo OpenXiangShan/GEM5 --ref codex/dtlb-refill-factorial --json`.
In the measured stats dump verify that the disabled source installed zero
entries (`crossFillFromPtw` for L2-only, `crossFillFromL2` for PTW-only).
Use the prior model commit `0004f86f8c` controls, CI runs 2448/2449
(48/48 off/both) and 2450/2451 (48/32 off/both), after checking the simulator
and KMHV3 configuration sources match. For each source compute CPI benefit
against its own store size's off run. Subtract benefit at 48 from benefit at
32 and compare that difference with the both-source result (+0.686 percentage
points). The L2-opportunity hypothesis predicts that L2-only retains most of
that positive difference and PTW-only retains less. The two source-only
benefits are not additive: extra writes compete for a port and for capacity.
