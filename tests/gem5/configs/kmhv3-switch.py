"""Exercise four cached Atomic to O3 handovers with a scalar RISC-V GCPT.

Run from the repository root with GCBV_REF_SO set to the normal REF.
    build/RISCV/gem5.fast tests/gem5/configs/kmhv3-switch.py --generic-rv-cpt=...

Use gcc_s04/7954, soplex_ref/5312 or bzip2_html/4314 for a short test.
Set XS_SWITCH_PREFIX=19000000 with mcf/6753 to test exclusive invalidation.
"""

import os
import sys
from pathlib import Path

import m5
from m5.objects import PMAChecker, RiscvAtomicSimpleCPU

repo = Path(__file__).resolve().parents[3]
sys.path[:0] = [str(repo / path) for path in (".", "configs", "configs/example")]
import kmhv3
from common import Simulation


def move_port(old, new):
    peer = old.peer
    assert peer is not None and peer.peer is old and new.peer is None
    old.peer = peer.peer = None
    new.connect(peer)


def run_switch_test(options, root, system, cpu_class):
    assert options.enable_difftest and len(system.cpu) == 1
    o3 = system.cpu[0]
    o3.switched_out = True
    o3.warmupInstCount = 0
    o3.max_insts_any_thread = 0
    system.mem_mode = "atomic"
    system.atomic = atomic = RiscvAtomicSimpleCPU(
        cpu_id=0,
        clk_domain=o3.clk_domain,
        system=system,
        workload=o3.workload,
        # Share the ISA because copyRegsFrom() does not copy the CSR file.
        isa=o3.isa,
        enable_difftest=True,
        difftest_ref_so=options.difftest_ref_so or "",
    )
    # BaseCPU transfers the same live reference at each handover.
    o3.enable_difftest = False
    atomic.mmu.pma_checker = PMAChecker(
        uncacheable=list(o3.mmu.pma_checker.uncacheable)
    )
    atomic.mmu.functional = True
    atomic.createThreads()
    atomic.createInterruptController()
    move_port(o3.icache_port, atomic.icache_port)
    move_port(o3.dcache_port, atomic.dcache_port)
    for name in ("itb", "dtb"):
        move_port(
            getattr(o3.mmu, name).walker.port,
            getattr(atomic.mmu, name).walker.port,
        )
    m5.instantiate()

    prefix = int(os.environ.get("XS_SWITCH_PREFIX", "100000"))
    target = 0
    current = atomic
    schedule = [(atomic, prefix), (o3, 150000)]
    schedule += [(atomic, 100000), (o3, 150000)] * 3
    for cpu, length in schedule:
        if cpu is not current:
            m5.drain()
            current.switchOut()
            mode = "atomic" if cpu is atomic else "timing"
            system.setMemoryMode(m5.params.allEnums["MemoryMode"](mode).getValue())
            cpu.takeOverFrom(current)
            current = cpu
        target += length
        # Atomic checks its stop before execute. Compensate for that
        # instruction and any extra retirement during the previous drain.
        other = atomic if cpu is o3 else o3
        left = target - other.totalInsts() - cpu.getCurrentInstCount(0)
        cpu.scheduleInstStop(0, left - int(cpu is atomic), "switch boundary")
        event = m5.simulate()
        assert event.getCause() == "switch boundary", event.getCause()
        assert abs(atomic.totalInsts() + o3.totalInsts() - target) < 32
    print("Cached CPU switch test passed")


Simulation.run_vanilla = run_switch_test
kmhv3.main()
