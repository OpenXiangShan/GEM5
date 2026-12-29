#!/usr/bin/env python3
"""Resolve and verify a variant of the pinned GEM5 NEMU release."""

import argparse
import hashlib
import json
from pathlib import Path

if __package__:
    from .variants import fragments
else:
    from variants import fragments


HERE = Path(__file__).resolve().parent
LOCK = json.loads((HERE / "lock.json").read_text())
RELEASE_ROOT = Path("/nfs/home/share/gem5_ci/ref/releases")
SO_NAME = "riscv64-nemu-interpreter-so"


def ref_path(variant, root=RELEASE_ROOT):
    if variant not in LOCK["variants"] + ["rtl"]:
        raise ValueError(f"Unknown NEMU variant: {variant}")
    return Path(root) / LOCK["release"] / variant / SO_NAME


def verify_ref(variant, root=RELEASE_ROOT):
    path = ref_path(variant, root)
    manifest = json.loads((path.parent / "manifest.json").read_text())
    for key, expected in (
        ("commit", LOCK["commit"]), ("release", LOCK["release"]),
        ("variant", variant), ("register_size", 1376),
        ("dependencies", LOCK["dependencies"]),
        ("lock_sha256", hashlib.sha256((HERE / "lock.json").read_bytes()).hexdigest()),
    ):
        if manifest[key] != expected:
            raise ValueError(f"NEMU manifest mismatch: {path}: {key}")
    for file, key in ((path, "sha256"),
                      (Path(str(path) + ".config"), "config_sha256")):
        if hashlib.sha256(file.read_bytes()).hexdigest() != manifest[key]:
            raise ValueError(f"NEMU checksum mismatch: {file}")
    for fragment in fragments(variant):
        if hashlib.sha256(fragment.read_bytes()).hexdigest() != \
                manifest["fragment_sha256"][fragment.name]:
            raise ValueError(f"NEMU config fragment mismatch: {fragment.name}")
    if variant == "rtl":
        profile = hashlib.sha256((HERE / "rtl_profile.c").read_bytes()).hexdigest()
        if profile != manifest["profile_sha256"]:
            raise ValueError("NEMU RTL profile mismatch")
    return path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("variant", choices=LOCK["variants"] + ["rtl"])
    parser.add_argument("--root", type=Path, default=RELEASE_ROOT)
    args = parser.parse_args()
    print(verify_ref(args.variant, args.root))


if __name__ == "__main__":
    main()
