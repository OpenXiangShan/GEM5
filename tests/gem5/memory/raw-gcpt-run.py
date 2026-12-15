"""Restore a native checkpoint after its raw GCPT inputs disappear."""

import gzip
import subprocess
import sys
from pathlib import Path

import m5
from m5.objects import (
    AddrRange,
    Root,
    SimpleMemory,
    SrcClockDomain,
    System,
    VoltageDomain,
)

restore = len(sys.argv) > 1
out = Path(m5.options.outdir).resolve()
source = Path(sys.argv[1]) if restore else out
image = source / "input.raw"
restorer = source / "restorer.bin"
data = bytes(range(256)) * 256
patch = b"partial-page override"
if not restore:
    with image.open("xb") as stream:
        stream.write(data)
    with restorer.open("xb") as stream:
        stream.write(patch)

system = System(
    mem_ranges=[AddrRange(0x80000000, size=len(data))],
    restore_from_gcpt=True,
    gcpt_file=str(image),
    gcpt_restorer_file=str(restorer),
    enable_mem_dedup=True,
)
system.clk_domain = SrcClockDomain(
    clock="1GHz", voltage_domain=VoltageDomain()
)
system.mem = SimpleMemory(range=system.mem_ranges[0])
system.system_port = system.mem.port
root = Root(full_system=True, system=system)
m5.instantiate(str(source / "native") if restore else None)
checkpoint = out / "native"
m5.checkpoint(str(checkpoint))
store, = checkpoint.glob("*.pmem")
with gzip.open(store, "rb") as stream:
    assert stream.read() == patch + data[len(patch):]

if not restore:
    assert image.read_bytes() == data
    image.unlink()
    restorer.unlink()
    # Instantiate in a fresh simulator with the same GCPT configuration.
    subprocess.run(
        [sys.executable, "-d", str(out / "reload"), __file__, str(out)],
        check=True,
    )
