"""Run from the gem5 root with GCBV_REF_SO set and an output directory."""

import configparser
from pathlib import Path
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent
PREFIX = "riscv64-linux-gnu-"
TP = "system.cpu[0].dcache.prefetcher.tp."


def simulate(name, source, insts, defines=(), params=()):
    out = Path(sys.argv[1]).resolve() / name
    out.mkdir(parents=True, exist_ok=True)
    elf = out / "test.elf"
    image = out / "test.bin"
    subprocess.run([
        PREFIX + "gcc", "-march=rv64imac_zba_zicsr", "-mabi=lp64",
        "-nostdlib", "-static", "-mno-relax",
        "-Wl,--build-id=none,-Ttext=0x80000000", *defines,
        HERE / source, "-o", elf
    ], check=True)
    subprocess.run([PREFIX + "objcopy", "-O", "binary", elf, image],
                   check=True)
    cmd = [
        "build/RISCV/gem5.opt", "-d", out,
        "--debug-flags=LLDPrefetcher,TemporalPrefetcher",
        "--debug-file=trace.log", "configs/example/kmhv3.py",
        "--mem-type=DDR4_2400_8x8", "--raw-cpt",
        f"--generic-rv-cpt={image}", "--l1d-enable-lldp",
        "--l1d-enable-tp", f"--maxinsts={insts}",
    ]
    for param in params:
        cmd.extend(["-P", TP + param])
    with (out / "run.log").open("w") as log:
        subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT, check=True)
    stats = {}
    with (out / "stats.txt").open() as lines:
        for line in lines:
            parts = line.split()
            if len(parts) > 1 and parts[1].isdigit():
                stats[parts[0]] = int(parts[1])
    assert stats["simInsts"] >= insts, out
    config = configparser.ConfigParser(strict=False, interpolation=None)
    config.read(out / "config.ini")
    if not params:
        tp = config["system.cpu.dcache.prefetcher.tp"]
        assert tp.getboolean("enable_accuracy_monitor")
        assert tp.getint("accuracy_window") == 1000
        assert tp.getint("unused_threshold") == 800
        assert tp.getint("backoff_cycles") == 100000
    return out, stats, config


def check_addresses(reverse=False, prefixed=False):
    name = "sfence" if reverse else "shadd"
    defines = ["-DREVERSE"] if reverse else []
    if prefixed:
        name = "prefixed"
        defines.append("-DWITH_PREFIX")
    out, stats, _ = simulate(name, "shadd.S", 46800 if prefixed else 34800,
                             defines)
    symbols = subprocess.check_output([PREFIX + "nm", out / "test.elf"],
                                      text=True)
    addr = {s: int(a, 16) for a, _, s in
            (line.split() for line in symbols.splitlines())}
    last_shift = 3 if prefixed else 2
    rules = {addr[f"index{i}"]: (k, offset, addr[f"data{i}"])
             for i, (k, offset) in enumerate(
                 [(1, 8), (2, -12), (3, 16), (last_shift, -4)], 1)}
    # The test loads positive 32-bit values, all greater than four.
    prefixes = {
        addr["index1"]: lambda x: x & -64,
        addr["index2"]: lambda x: x - 4,
        addr["index3"]: lambda x: x >> 6,
        addr["index4"]: lambda x: x >> 6,
    }
    bases = {}
    replayed = set()
    flushed = 0
    with (out / "trace.log").open() as lines:
        for line in lines:
            if "Flush SHxADD" in line:
                bases.clear()
                flushed += 1
                continue
            if "SHxADD row=" not in line and "prefetch PCp=" not in line:
                continue
            f = {key: int(val, 0) for key, val in
                 re.findall(r"(\w+)=(0x[\da-f]+|\d+)", line)}
            pc = f["PCp"]
            shift, offset, initial = rules[pc]
            if "base" in f:
                if not f["paired"]:
                    continue
                base = f["base"]
                assert base == initial or (
                    pc == addr["index2"] and base == addr["changed"]), line
                previous, conf = bases.get(pc, (None, 0))
                assert f["conf"] == (min(3, conf + 1)
                                     if previous == base else 1), line
                bases[pc] = base, f["conf"]
            else:
                base, conf = bases[pc]
                assert conf >= 3, line
                value = f["value"]
                index = prefixes[pc](value) if prefixed else value
                assert f["va"] == base + (index << shift) + offset, line
                replayed.add(pc)
    key = "system.cpu.dcache.prefetcher.lldp.lldp.shAdd"
    assert stats[f"system.cpu.decode.fusedInsts::sll{last_shift}add"] > 0
    assert replayed == rules.keys() and stats[key + "Issued"] > 0
    assert bases[addr["index2"]] == (addr["changed"], 3)
    if reverse:
        assert flushed == 4
    else:
        assert stats[key + "Changed"] > 0
        assert stats[key + "Unpaired"] == 0
    print(name, {k: stats[key + k] for k in
                 ("Samples", "Unpaired", "Changed", "Stale", "Issued")})


def check_monitor(enabled, joint=False):
    params = ["accuracy_window=8", "unused_threshold=3",
              "backoff_cycles=30000", f"enable_accuracy_monitor={enabled}"]
    name = "joint" if joint else ("monitor" if enabled else "control")
    out, stats, config = simulate(name, "monitor.S",
                                  310000 if joint else 380000,
                                  ["-DJOINT"] if joint else [], params)
    period = config.getint("system.cpu_clk_domain", "clock")
    resume = pauses = resumed = 0
    with (out / "trace.log").open() as lines:
        for line in lines:
            if "prefetcher.tp:" not in line:
                continue
            tick = int(line.split(":")[0])
            if "TP accuracy backoff" in line:
                assert tick >= resume, line
                resume = tick + 30000 * period
                pauses += 1
            if "issue pc=" in line or "replay pc=" in line:
                assert tick >= resume, line
                resumed = pauses
    key = "system.cpu.dcache.prefetcher.tp.tp."
    assert pauses == stats[key + "backoffs"]
    assert stats[key + "queued"] > 0
    if enabled:
        assert resumed and stats[key + "pausedGroups"] > 0
        assert stats[key + "backoffDrops"] > 0
    else:
        assert pauses == stats[key + "pausedCycles"] == 0
    if joint:
        assert stats[key + "pausedCooperative"] > 0
        assert stats["system.cpu.dcache.prefetcher.lldp.lldp.shAddIssued"]
    print(name, {k: stats[key + k] for k in
                 ("trains", "queued", "backoffs", "backoffDrops",
                  "pausedCooperative")})


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("Usage: python3 util/xs_scripts/lldp_tp/check.py OUTDIR")
    check_addresses(False)
    check_addresses(True)
    check_addresses(prefixed=True)
    check_monitor(True)
    check_monitor(False)
    check_monitor(True, joint=True)
