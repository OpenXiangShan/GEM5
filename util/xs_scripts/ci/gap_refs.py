"""Resolve a verified NEMU memory window for each selected GAP guest size."""

import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

# This additional build uses the pinned R5 sources and a 4 GiB CONFIG_MSIZE.
# Keep it separate from the published R5 release and pin the external binary.
GAP_REF_ROOT = Path("/nfs/home/mayuexiao/GAP/ci/ref/releases")
GAP_REF_SHA256 = "706c05cc83f5bccac1b1e9422f2f5a308b9e4d974174e7339255a71e1ad2afca"


def resolve_gap_refs(repo, guests, normal, custom):
    tested = repo / "util/nemu_ref/resolve.py"
    if custom or not tested.is_file():
        # Old checkouts have no single-core COW switch. An explicit reference
        # must still support private memory, as in the original GAP workflow.
        config = Path(str(normal) + ".config")
        if (
            config.is_file()
            and "CONFIG_ENABLE_MEM_DEDUP=y" in config.read_text().splitlines()
        ):
            raise ValueError("Custom GAP REF must use private memory")
        return {ram: normal for ram in guests}, False

    reference = json.loads((normal.parent / "manifest.json").read_text())
    paths = {}
    for ram in sorted(guests):
        if ram == 4:
            variant = "normal-dedup-4g"
            helper = Path(__file__).resolve().parents[2] / "nemu_ref/resolve.py"
            root = Path(os.getenv("GAP_4G_REF_ROOT", str(GAP_REF_ROOT)))
            args = [helper, variant, "--root", root]
        elif ram == 8:
            variant = "normal-dedup"
            args = [tested, variant]
        else:
            raise ValueError(f"Unsupported GAP guest RAM: {ram}")
        path = Path(subprocess.check_output([sys.executable, *args], text=True).strip())
        if not path.is_absolute() or not path.is_file():
            raise ValueError(f"Unreadable GAP REF: {path}")
        if (
            ram == 4
            and root == GAP_REF_ROOT
            and hashlib.sha256(path.read_bytes()).hexdigest() != GAP_REF_SHA256
        ):
            raise ValueError("Unexpected 4 GiB GAP REF binary")
        manifest = json.loads((path.parent / "manifest.json").read_text())
        for key in ("commit", "dependencies", "register_size", "lock_sha256"):
            if manifest[key] != reference[key]:
                raise ValueError(f"GAP REF mismatch for {ram} GiB: {key}")
        config = set(Path(str(path) + ".config").read_text().splitlines())
        required = {f"CONFIG_MSIZE={ram << 30:#x}", "CONFIG_ENABLE_MEM_DEDUP=y"}
        if manifest["variant"] != variant or not required <= config:
            raise ValueError(f"Incompatible {ram} GiB GAP REF: {path}")
        paths[ram] = path
    return paths, True


def archive_gap_refs(directory, refs):
    with (directory / "metadata.txt").open("a") as output:
        for ram, ref in sorted(refs.items()):
            print(f"ref_so_{ram}g: {ref}", file=output)
            manifest = ref.parent / "manifest.json"
            if manifest.is_file():
                shutil.copyfile(manifest, directory / f"ref-manifest-{ram}g.json")
