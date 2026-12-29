"""Shared configuration inputs for building and verifying NEMU variants."""

from pathlib import Path


HERE = Path(__file__).resolve().parent


def fragments(variant):
    names = ["common.config"]
    if variant in ("normal", "normal-dedup", "rtl"):
        names.append("scalar.config")
    if variant == "rtl":
        names.append("normal.config")
    names.append(f"{variant}.config")
    return [HERE / name for name in names]
