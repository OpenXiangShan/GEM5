"""Print the manual-perf workflow inputs for one omnetpp source ablation."""

import argparse
import json
import re


def inputs(revision, store_size, source):
    return {
        "branch": revision,
        "note": f"DTLB-source {revision[:10]} L48 S{store_size} {source}",
        "configuration": "kmhv3.py",
        "benchmark_type": "spec06-rva23-novec-gcc16-0.3c",
        "specific_benchmarks": "omnetpp_18492",
        "extra_args": " ".join((
            "--warmup-insts-no-switch=20000000",
            "--maxinsts=40000000",
            "--disable-l1-direct-compression",
            "--l1-load-tlb-size=48",
            f"--l1-store-tlb-size={store_size}",
            "--l1-store-to-load-refill=always",
            f"--l1-store-to-load-source={source}",
            "--l1-store-to-load-timing=limited",
        )),
    }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("revision", help="full tested commit SHA")
    parser.add_argument("store_size", type=int, choices=(48, 32))
    parser.add_argument("source", choices=("l2", "ptw"))
    args = parser.parse_args()
    if not re.fullmatch(r"[0-9a-f]{40}", args.revision):
        parser.error("pass a full 40-character commit SHA")
    print(json.dumps(inputs(args.revision, args.store_size, args.source)))
