"""Resolve the single-core NEMU reference used by KMH-V2 performance CI."""

import argparse
import hashlib
import sys
from pathlib import Path


REFERENCE = Path("/nfs/home/share/gem5_ci/ref/normal/riscv64-nemu-notama-tvalref-so")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("variant", choices=["normal"])
    parser.parse_args()

    try:
        digest = hashlib.sha256(REFERENCE.read_bytes()).hexdigest()
    except OSError as error:
        parser.exit(1, f"Cannot read KMH-V2 NEMU REF: {error}\n")

    print(f"KMH-V2 NEMU REF SHA-256: {digest}", file=sys.stderr)
    print(REFERENCE)


if __name__ == "__main__":
    main()
