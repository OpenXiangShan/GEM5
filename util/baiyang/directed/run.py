"""Force port retry and validate masked, multiline, and restored data."""
import argparse

import m5
from m5.objects import AddrRange, Baiyang, BaiyangTest, Root, SrcClockDomain
from m5.objects import System, VoltageDomain

parser = argparse.ArgumentParser()
parser.add_argument("--restore")
parser.add_argument("--checkpoint")
parser.add_argument("--base", type=lambda value: int(value, 0), default=0x80000000)
args = parser.parse_args()
system = System(mem_mode="timing", mem_ranges=[AddrRange(args.base, size="4KiB")])
system.clk_domain = SrcClockDomain(clock="3GHz", voltage_domain=VoltageDomain())
system.tester = BaiyangTest(restore=bool(args.restore), base=args.base)
system.mem = Baiyang(range=system.mem_ranges[0], queue_size=8, axi_outstanding=4)
system.tester.port = system.mem.port
# Keep the system port connected without inserting a response-buffering
# crossbar between the tester and the device under test.
from m5.objects import SimpleMemory
system.terminator = SimpleMemory(range=AddrRange(0, size="4KiB"),
                                 in_addr_map=False, null=True)
system.system_port = system.terminator.port
root = Root(full_system=False, system=system)
m5.instantiate(args.restore)
# Requests are queued, but the 3 GHz reference clock needs about 2.47 us
# for training. Drain with live requests, then resume to collect the result.
m5.simulate(1_000_000)
assert not system.mem.dataDrained(), "pending requests were not visible"
m5.drain()
assert system.mem.dataDrained(), "drain completed with unfinished RAM work"
event = m5.simulate(100_000_000)
if event.getCause() != "Baiyang directed PASS":
    raise RuntimeError(f"Unexpected exit: {event.getCause()}")
if args.checkpoint:
    m5.checkpoint(args.checkpoint)
m5.stats.dump()
print(f"PASS: directed port and memory checks at tick {m5.curTick()}")
