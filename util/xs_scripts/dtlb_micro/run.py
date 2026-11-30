#!/usr/bin/env python3
"""Build and run a directed Sv39 DTLB workload in XiangShan gem5."""

import argparse
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys


HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
CASES = {"same-page": 0, "disjoint": 1, "pollution": 2, "remap": 3}
DEFAULT_REF = Path(
    "/nfs/home/share/gem5_ci/ref/normal/riscv64-nemu-interpreter-so"
)
SUCCESS = "because m5_exit instruction encountered"


def main(argv):
    parser = argparse.ArgumentParser(
        description=__doc__, epilog="Put extra gem5 config arguments after --."
    )
    parser.add_argument("scenario", choices=CASES)
    parser.add_argument("--outdir", type=Path, required=True)
    parser.add_argument(
        "--gem5", type=Path, default=REPO / "build/RISCV/gem5.opt"
    )
    parser.add_argument(
        "--config", type=Path, default=REPO / "configs/example/kmhv3.py"
    )
    parser.add_argument("--cross-prefix", default="riscv64-linux-gnu-")
    parser.add_argument(
        "--ref",
        type=Path,
        default=os.environ.get("GCBV_REF_SO") or DEFAULT_REF,
    )
    parser.add_argument("--pages", type=int, default=48)
    parser.add_argument("--hot-pages", type=int)
    parser.add_argument("--stride-pages", type=int, default=1)
    parser.add_argument("--gap", type=int, default=4)
    parser.add_argument("--rounds", type=int, default=8)
    parser.add_argument(
        "--overlap",
        action="store_true",
        help="omit the fence between accesses",
    )
    parser.add_argument("--no-difftest", action="store_true")
    parser.add_argument("--reset-stats", action="store_true")
    parser.add_argument("--compression", action="store_true")
    if "--" in argv:
        separator = argv.index("--")
        argv, extra = argv[:separator], argv[separator + 1 :]
    else:
        extra = []
    args = parser.parse_args(argv)
    if args.hot_pages is None:
        args.hot_pages = min(24, args.pages)
    if not 1 <= args.pages <= 512 or not 1 <= args.stride_pages <= 512:
        parser.error("pages and stride-pages must be in [1, 512]")
    if (args.pages - 1) * args.stride_pages >= 512:
        parser.error("the virtual pages must fit within one leaf table")
    if not 1 <= args.hot_pages <= args.pages:
        parser.error("hot-pages must be between 1 and pages")
    if not 0 <= args.gap <= 256 or not 1 <= args.rounds <= 512:
        parser.error("gap must be in [0, 256] and rounds in [1, 512]")
    if args.reset_stats and (not args.no_difftest or args.scenario == "remap"):
        parser.error("reset-stats requires a stream and --no-difftest")
    if args.overlap and args.scenario == "remap":
        parser.error("overlap needs a performance stream")
    gem5 = args.gem5.resolve()
    config = args.config.resolve()
    ref = args.ref.resolve()
    if not gem5.is_file() or not os.access(gem5, os.X_OK):
        parser.error(f"gem5 binary is unavailable: {gem5}")
    if not config.is_file():
        parser.error(f"gem5 config is unavailable: {config}")
    if not args.no_difftest and not ref.is_file():
        parser.error(f"difftest reference is unavailable: {ref}")

    out = args.outdir.resolve()
    out.mkdir(parents=True, exist_ok=True)
    elf = out / "split-dtlb.elf"
    image = out / "split-dtlb.bin"
    definitions = {
        "CASE": CASES[args.scenario],
        "PAGES": args.pages,
        "HOT_PAGES": args.hot_pages,
        "STRIDE_PAGES": args.stride_pages,
        "GAP": args.gap,
        "ROUNDS": args.rounds,
        "OVERLAP": int(args.overlap),
        "RESET_STATS": int(args.reset_stats),
    }
    compile_cmd = [
        args.cross_prefix + "gcc",
        "-nostdlib",
        "-static",
        "-fno-pie",
        "-no-pie",
        "-march=rv64gc",
        "-mabi=lp64d",
        f"-I{REPO / 'include'}",
        "-Wl,--build-id=none",
        "-T",
        str(HERE / "split-dtlb.ld"),
        *[f"-D{name}={value}" for name, value in definitions.items()],
        str(HERE / "split-dtlb.S"),
        "-o",
        str(elf),
    ]
    objcopy_cmd = [
        args.cross_prefix + "objcopy", "-O", "binary", str(elf), str(image)
    ]
    limit = max(
        100_000, args.rounds * args.pages * (40 + 2 * args.gap) + 40_000
    )
    difftest = (
        "--disable-difftest" if args.no_difftest
        else f"--difftest-ref-so={ref}"
    )
    run_cmd = [
        str(gem5),
        f"--outdir={out / 'm5out'}",
        str(config),
        "--raw-cpt",
        f"--generic-rv-cpt={image}",
        "--mem-type=DDR3_1600_8x8",
        "--mem-size=256MB",
        "--no-pf",
        f"--maxinsts={limit}",
        *([] if args.compression else ["--disable-l1-direct-compression"]),
        difftest,
        *extra,
    ]
    record = {
        "definitions": definitions,
        "commands": [compile_cmd, objcopy_cmd, run_cmd],
    }
    (out / "commands.json").write_text(
        json.dumps(record, indent=2) + "\n"
    )
    # Older matching config sets can also be run from an external directory.
    env = os.environ.copy()
    env["PYTHONPATH"] = os.pathsep.join(
        filter(None, (str(REPO), env.get("PYTHONPATH")))
    )
    log = out / "gem5.log"
    for command in (compile_cmd, objcopy_cmd):
        subprocess.run(command, cwd=REPO, check=True)
    print(shlex.join(run_cmd), flush=True)
    with log.open("w") as stream:
        result = subprocess.run(
            run_cmd, cwd=REPO, env=env, stdout=stream, stderr=subprocess.STDOUT
        )
    with log.open() as stream:
        exit_line = next(
            (line.rstrip() for line in stream if SUCCESS in line), None
        )
    if result.returncode or not exit_line:
        print(
            f"FAILED: {args.scenario} (gem5 status {result.returncode})\n"
            f"{log}",
            file=sys.stderr,
        )
        return 1
    print(f"PASS: {args.scenario}: {exit_line}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
