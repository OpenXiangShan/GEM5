import concurrent.futures
import csv
import re
import subprocess
import sys
from pathlib import Path

folder = Path(sys.argv[1]).resolve()
exe = folder.parent / "replay"


def run(p):
    dest = p.parent / "pc.csv"
    if dest.exists() and dest.stat().st_mtime > exe.stat().st_mtime:
        return
    stats = (p.parent / "stats.txt").read_text()
    warm, roi = re.findall(r"^system.cpu.valuePred.VPsupported\s+(\d+)", stats, re.M)
    tmp = dest.with_suffix(".tmp")
    with tmp.open("w") as f:
        proc = subprocess.Popen(
            ["zstdcat", p.parent / "loads.txt.zst"], stdout=subprocess.PIPE
        )
        ret = subprocess.run([exe, warm, roi], stdin=proc.stdout, stdout=f)
        proc.stdout.close()
        assert not proc.wait() and not ret.returncode, p
    rows = list(csv.DictReader(tmp.open()))
    assert sum(int(r["n"]) for r in rows) == int(roi)
    for stat, keys in [
        ("VPpredicted", ["base0"]),
        ("VPcorrected", ["base0", "base0_bad"]),
    ]:
        val = int(
            re.findall(r"^system.cpu.valuePred." + stat + r"\s+(\d+)", stats, re.M)[-1]
        )
        assert (
            sum(
                int(r[keys[0]]) - (int(r[keys[1]]) if len(keys) > 1 else 0)
                for r in rows
            )
            == val
        ), p
    tmp.rename(dest)


with concurrent.futures.ThreadPoolExecutor(16) as pool:
    list(pool.map(run, folder.glob("*/done")))
