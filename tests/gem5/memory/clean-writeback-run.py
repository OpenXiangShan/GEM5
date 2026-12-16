"""L2 evicts A while L1 still holds it. Later L1 sends only CleanEvict.

The final read of A must hit the victim L3 when the path is enabled.
With forwarding disabled the original hierarchy performs four DRAM reads.
"""

import argparse

import m5
from m5.objects import (
    NULL,
    AddrRange,
    Cache,
    L2CacheSlice,
    L2CacheWrapper,
    L2XBar,
    PyTrafficGen,
    Root,
    SimpleMemory,
    SrcClockDomain,
    System,
    SystemXBar,
    VoltageDomain,
)

parser = argparse.ArgumentParser()
parser.add_argument('--wrapped', action='store_true')
parser.add_argument('--forward', action='store_true')
args = parser.parse_args()


def cache(size, assoc, level):
    return Cache(
        size=size, assoc=assoc, cache_level=level, tag_latency=1,
        data_latency=1, response_latency=1, mshrs=8, tgts_per_mshr=12,
        writeback_clean=level == 2, prefetcher=NULL,
        clusivity='mostly_excl' if level == 3 else 'mostly_incl')


system = System(mem_mode='timing', mem_ranges=[AddrRange('16MB')])
system.clk_domain = SrcClockDomain(
    clock='1GHz', voltage_domain=VoltageDomain())
system.cpu = PyTrafficGen()
system.l1 = cache('256B', 2, 1)
system.l1.is_read_only = True
system.l2 = cache('512B', 1, 2)
system.l3 = cache('4kB', 4, 3)
system.l2.forward_cached_writeback_clean = args.forward
system.to_l2 = L2XBar(width=64)
system.to_l3 = L2XBar(width=64, forward_cached_writeback_clean=args.forward)
system.membus = SystemXBar()
system.memory = SimpleMemory(range=system.mem_ranges[0], latency='20ns')
system.cpu.port = system.l1.cpu_side
system.l1.mem_side = system.to_l2.cpu_side_ports
if args.wrapped:
    system.wrapper = L2CacheWrapper(
        num_slices=1, cache_size='512B', cache_assoc=1, prefetcher=NULL)
    system.pipeline = L2CacheSlice()
    system.inner = L2XBar(width=64, forward_cached_writeback_clean=args.forward)
    system.wrapper.addCacheAccessor(system.l2)
    system.wrapper.addSliceAccessor(system.pipeline)
    system.pipeline.setCacheAccessor(system.l2)
    system.wrapper.cpu_side = system.to_l2.mem_side_ports
    system.pipeline.cpu_side = system.wrapper.slice_cpuside_ports
    system.pipeline.inner_cpu_port = system.l2.cpu_side
    system.l2.mem_side = system.pipeline.inner_mem_port
    system.pipeline.mem_side = system.inner.cpu_side_ports
    system.inner.mem_side_ports = system.to_l3.cpu_side_ports
else:
    system.l2.cpu_side = system.to_l2.mem_side_ports
    system.l2.mem_side = system.to_l3.cpu_side_ports
system.to_l3.mem_side_ports = system.l3.cpu_side
system.l3.mem_side = system.membus.cpu_side_ports
system.memory.port = system.membus.mem_side_ports
system.system_port = system.membus.cpu_side_ports
root = Root(full_system=False, system=system)
m5.instantiate()


def reads():
    # A and B conflict in L2. A, B and C compete for two L1 ways.
    for addr in (0x1000, 0x1200, 0x1080, 0x1000):
        yield system.cpu.createLinear(
            200000, addr, addr + 64, 64, 1000, 1000, 100, 64)
    yield system.cpu.createExit(10000)


system.cpu.start(reads())
event = m5.simulate(2000000)
if 'encountered the exit state' not in event.getCause():
    raise RuntimeError(event.getCause())
reads_stat = next(s for s in system.memory.getStats() if s.name == 'numReads')
reads_stat.prepare()
expected = 3 if args.forward else 4
if sum(reads_stat.value) != expected:
    raise RuntimeError(
        f'Expected {expected} DRAM reads, got {reads_stat.value}')
