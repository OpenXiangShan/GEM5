"""Run the self-checking Sv39 fault-only-first test on RiscvMinorCPU.

From tests/test-progs/riscv-vleff:
    riscv64-linux-gnu-as -march=rv64gcv -o /tmp/split.o page-split.S
    riscv64-linux-gnu-ld -Ttext=0x80000000 -o /tmp/split.elf /tmp/split.o
    ../../../build/RISCV/gem5.fast run-minor.py /tmp/split.elf
"""

import sys

import m5
from m5.objects import (
    AddrRange,
    RiscvBareMetal,
    RiscvMinorCPU,
    Root,
    SimpleMemory,
    SrcClockDomain,
    System,
    SystemXBar,
    VoltageDomain,
)
from m5.objects.BaseMinorCPU import minorMakeOpClassSet


# Include the ELF header page below the text segment at 0x80000000.
system = System(
    mem_mode="timing", mem_ranges=[AddrRange(0x7F000000, size="32MiB")]
)
system.clk_domain = SrcClockDomain(
    clock="1GHz", voltage_domain=VoltageDomain()
)
system.membus = SystemXBar()
system.mem = SimpleMemory(range=system.mem_ranges[0])
system.mem.port = system.membus.mem_side_ports
system.system_port = system.membus.cpu_side_ports
system.workload = RiscvBareMetal(bootloader=sys.argv[1])
system.cpu = RiscvMinorCPU()
# Minor's default integer units lack the branch and jump classes used here.
system.cpu.executeFuncUnits.funcUnits[0].opClasses = minorMakeOpClassSet(
    ["IntAlu", "IntJp", "IntBr"]
)
system.cpu.createThreads()
system.cpu.createInterruptController()
system.cpu.connectBus(system.membus)

root = Root(full_system=True, system=system)
m5.instantiate()
# The guest loops on a failed check and executes m5_exit only on success.
event = m5.simulate(100_000_000)
if not event.getCause().startswith("m5_exit instruction encountered"):
    print(f"page-split failed: {event.getCause()}", file=sys.stderr)
    sys.exit(1)
print("PASS: MinorCPU fault-only-first page split")
