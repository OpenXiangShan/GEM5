"""Resolve the single-core NEMU reference used by KMH-V2 performance CI."""

import argparse
import hashlib
from pathlib import Path


REFERENCE = Path("/nfs/home/share/gem5_ci/ref/normal/riscv64-nemu-notama-tvalref-so")
SHA256 = "6dbcb644b779063bd30c35c29b913e41af99d5c7dcca823a6b460797bed89177"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("variant", choices=["normal"])
    parser.parse_args()

    try:
        digest = hashlib.sha256(REFERENCE.read_bytes()).hexdigest()
    except OSError as error:
        parser.exit(1, f"Cannot read KMH-V2 NEMU REF: {error}\n")

    if digest != SHA256:
        parser.exit(1, f"Unexpected SHA-256 for {REFERENCE}: {digest}\n")

    print(REFERENCE)


if __name__ == "__main__":
    main()
