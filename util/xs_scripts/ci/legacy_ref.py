"""Resolve a private-memory REF for checkouts with the pre-FCSR ABI."""

import hashlib
from pathlib import Path

# The published file has the same name on both filesystems. Node exports a
# 1368-byte ABI, and the older open build predates the size export entirely.
LEGACY = Path("/nfs/home/share/gem5_ci/ref/normal/riscv64-nemu-notama-tvalref-so")
KNOWN_REFS = {
    "f7434af0d5690a16ac56a5ba297bc1e75ca1f1ab9721151d0c0201598bf11350",
    "6dbcb644b779063bd30c35c29b913e41af99d5c7dcca823a6b460797bed89177",
}


def legacy_ref():
    # A 1376-byte REF would overrun the old 1368-byte register buffer.
    if hashlib.sha256(LEGACY.read_bytes()).hexdigest() not in KNOWN_REFS:
        raise ValueError(f"Unverified legacy REF for pre-FCSR checkout: {LEGACY}")
    return LEGACY


if __name__ == "__main__":
    print(legacy_ref())
