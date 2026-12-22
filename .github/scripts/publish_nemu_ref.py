"""Build or copy one locked NEMU release and install it without replacement."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


ROOT = Path("/nfs/home/share/gem5_ci/ref/releases")
SO = "riscv64-nemu-interpreter-so"
FILES = ("manifest.json", SO, SO + ".config", SO + ".autoconf.h")
DEPS = {
    "resource/softfloat/repo": "ucb-bar/berkeley-softfloat-3",
    "resource/gcpt_restore": "OpenXiangShan/LibCheckpointAlpha",
    "resource/LibCheckpoint": "OpenXiangShan/LibCheckpoint",
    "resource/nanopb": "nanopb/nanopb",
}


def read_lock(recipe):
    lock = json.loads((recipe / "lock.json").read_text())
    # Both the original list and the per-profile mapping iterate over names.
    variants = lock["variants"]
    if (not isinstance(variants, (dict, list)) or not variants
            or len(set(variants)) != len(variants) or "recipe" in variants):
        raise ValueError("Invalid variants")
    for name in [lock["release"], *variants]:
        if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]*", name):
            raise ValueError(f"Invalid release or variant: {name}")
    return lock


def fetch_sources(lock, source):
    if lock["dependencies"].keys() != DEPS.keys():
        raise ValueError("Check pinned dependency repositories")
    repos = [(source, lock["repository"], lock["commit"])]
    for path, repo in DEPS.items():
        repos.append((source / path, f"https://github.com/{repo}.git",
                      lock["dependencies"][path]))
    for dest, url, sha in repos:
        if not re.fullmatch("[0-9a-f]{40}", sha):
            raise ValueError(f"Expected a pinned commit for {url}")
        subprocess.run(["git", "init", "-q", dest], check=True)
        subprocess.run(["git", "-C", dest, "fetch", "--depth=1", "--no-tags",
                        "--", url, sha], check=True)


def digest(directory):
    """Hash the sorted sha256sum listing, independent of archive metadata."""
    checksum = hashlib.sha256()
    if directory.is_symlink() or not directory.is_dir():
        raise ValueError(f"Invalid release directory: {directory}")
    paths = directory.rglob("*")
    for path in sorted(paths, key=lambda p: p.relative_to(directory).as_posix()):
        if path.is_symlink() or not (path.is_dir() or path.is_file()):
            raise ValueError(f"Unexpected file: {path}")
        if path.is_file():
            sha = hashlib.sha256(path.read_bytes()).hexdigest()
            checksum.update(f"{sha}  {path.relative_to(directory)}\n".encode())
    return checksum.hexdigest()


def package(recipe, release, bundle):
    lock = read_lock(recipe)
    bundle.mkdir()
    snapshot = bundle / "recipe"
    snapshot.mkdir()
    for pattern in ("*.config", "lock.json", "build.py", "resolve.py", "*.md"):
        for path in recipe.glob(pattern):
            shutil.copyfile(path, snapshot / path.name)
    for variant in lock["variants"]:
        target = bundle / variant
        target.mkdir()
        for name in FILES:
            shutil.copyfile(release / variant / name, target / name)
    return digest(bundle)


def verify(directory, recipe, lock, expected):
    if digest(directory) != expected:
        raise ValueError(f"Release checksum mismatch: {directory}")
    for variant in lock["variants"]:
        subprocess.run([sys.executable, "-I", "-B", recipe / "resolve.py",
                        variant, "--root", directory.parent], check=True)


def install(bundle, root, expected):
    # Check the entire artifact before trusting its recipe or loading any SO.
    if digest(bundle) != expected:
        raise ValueError("Artifact checksum mismatch")
    recipe = bundle / "recipe"
    lock = read_lock(recipe)
    for variant in lock["variants"]:
        # Probe the verified private copy, never execute code from the share.
        path = bundle / variant / SO
        abi = subprocess.check_output([
            sys.executable, "-I", "-c",
            "import ctypes, sys; lib = ctypes.CDLL(sys.argv[1]); "
            "print(ctypes.c_uint.in_dll(lib, 'DIFFTEST_REG_SIZE').value)",
            path.resolve(),
        ], text=True)
        manifest = json.loads((path.parent / "manifest.json").read_text())
        if int(abi) != manifest["register_size"]:
            raise ValueError(f"Unexpected register ABI: {variant}")
    dest = root / lock["release"]
    if not dest.exists() and not dest.is_symlink():
        with tempfile.TemporaryDirectory(dir=root, prefix=".ref-") as tmp:
            stage = Path(tmp) / dest.name
            shutil.copytree(bundle, stage)
            # Actions downloads and the runner umask can change permissions.
            for path in [stage, *stage.rglob("*")]:
                path.chmod(0o755 if path.is_dir() or path.name == SO else 0o644)
            verify(stage, recipe, lock, expected)
            subprocess.run(["mv", "-T", "-n", stage, dest], check=True)
    # A concurrent publisher or another runner on the same mount may win.
    verify(dest, recipe, lock, expected)
    print(f"Verified {dest} SHA256 {expected}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bundle", type=Path)
    parser.add_argument("--root", type=Path, default=ROOT)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--recipe", type=Path, help="Reviewed util/nemu_ref checkout")
    mode.add_argument("--install", metavar="SHA256", help="Expected bundle digest")
    parser.add_argument("--reuse", help="Trusted digest of a published release")
    args = parser.parse_args()
    if args.install is not None:
        install(args.bundle, args.root, args.install)
        return

    lock = read_lock(args.recipe)
    dest = args.root / lock["release"]
    with tempfile.TemporaryDirectory() as tmp:
        if args.reuse:
            if digest(dest) != args.reuse:
                raise ValueError("Existing release differs from trusted digest")
            checksum = package(args.recipe, dest, args.bundle)
            if checksum != args.reuse:
                raise ValueError("Check the original recipe revision")
        else:
            if dest.exists() or dest.is_symlink():
                raise FileExistsError(f"{dest} exists. Supply a trusted reuse digest.")
            source = Path(tmp) / "NEMU"
            fetch_sources(lock, source)
            output = Path(tmp) / lock["release"]
            try:
                subprocess.run([
                    sys.executable, "-I", args.recipe / "build.py",
                    "--source", source, "--output", output,
                ], check=True)
            except subprocess.CalledProcessError:
                for log in output.glob("*/build.log"):
                    if not (log.parent / "manifest.json").exists():
                        subprocess.run(["tail", "-n", "60", log])
                raise
            checksum = package(args.recipe, output, args.bundle)
    print(f"Bundle SHA256 {checksum}", flush=True)
    install(args.bundle, args.root, checksum)
    if "GITHUB_OUTPUT" in os.environ:
        with open(os.environ["GITHUB_OUTPUT"], "a") as output:
            print(f"digest={checksum}", file=output)


if __name__ == "__main__":
    main()
