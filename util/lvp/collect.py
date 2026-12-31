"""Collect KMHV3 scalar load traces from each input's top SimPoint."""

import argparse
import concurrent.futures
import csv
import json
import os
from pathlib import Path
import subprocess

root = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser()
parser.add_argument("output", type=Path)
parser.add_argument("-j", type=int, default=8)
parser.add_argument("--select", default="")
parser.add_argument("--rank", type=int, default=1)
parser.add_argument("--extra", nargs=argparse.REMAINDER, default=[])
args = parser.parse_args()
out = args.output.resolve()
out.mkdir(parents=True, exist_ok=True)
rows = []
for suite, name in zip(
    ("06", "17", "26"),
    (
        "spec06_gcc16_rva23_novec_260820",
        "spec17_rate_gcc16_rva23_novec_260904",
        "spec26_rate_gcc15_rv64gcb_260718",
    ),
):
    folder = Path("/nfs/home/share/checkpoints_profiles") / name
    for sub in sorted((folder / "checkpoint").iterdir()):
        if not sub.is_dir() or "specrand" in sub.name:
            continue
        points = json.loads((folder / "json" / (sub.name + ".json")).read_text())[
            sub.name
        ]["points"]
        ordered = sorted(points, key=lambda p: -float(points[p]))
        if len(ordered) < args.rank:
            continue
        pt = ordered[args.rank - 1]
        (path,) = (sub / pt).glob("*.zstd")
        rows.append((suite, sub.name, pt, points[pt], str(path)))
signature = json.dumps([rows, args.extra])
meta = out / "capture.json"
if meta.exists() and meta.read_text() != signature:
    raise RuntimeError("Use a separate output directory per configuration")
meta.write_text(signature)
with open(out / "inputs.csv", "w") as f:
    csv.writer(f).writerows(rows)
print("inputs", len(rows), flush=True)


def run(row):
    suite, name, pt, _, path = row
    dest = out / (suite + "-" + name)
    if (dest / "done").exists() or (
        args.select and not any(dest.name.startswith(x) for x in args.select.split(","))
    ):
        return
    if (dest / "loads.txt").exists():
        raise RuntimeError(f"Partial capture in {dest}, inspect before retrying")
    dest.mkdir(exist_ok=True)
    cmd = [
        str(root / "build/RISCV/gem5.opt"),
        "--outdir=.",
        "--debug-flags=LVPCommit",
        "--debug-file=loads.txt",
        str(root / "configs/example/kmhv3.py"),
        "--enable-mem-dedup",
        "--enable-difftest",
        "--enable-value-prediction",
        "--lvp-period-threshold=32",
        "--lvp-period-penalty=512",
        "--lvp-period-entries=128",
        "--lvp-period-max=16",
        "--warmup-insts-no-switch=2000000",
        "--maxinsts=4000000",
        "--generic-rv-cpt=" + path,
    ] + args.extra
    with (dest / "log").open("w") as f:
        ret = subprocess.run(cmd, cwd=dest, stdout=f, stderr=subprocess.STDOUT)
    if ret.returncode or "max instruction count" not in (dest / "log").read_text():
        raise RuntimeError(f"Check {dest}/log")
    subprocess.run(["zstd", "-q", "-f", "--rm", "loads.txt"], cwd=dest, check=True)
    (dest / "done").touch()
    print("OK", dest.name, flush=True)


if args.select != "list":
    assert os.environ.get("GCBV_REF_SO")
    with concurrent.futures.ThreadPoolExecutor(args.j) as pool:
        list(pool.map(run, rows))
