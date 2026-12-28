"""Write the regular GCC16 SPEC06 PR workload list using local profiles."""

import json
from pathlib import Path
import sys

from .benchmarks import CATALOG


ETA_DIR = Path("/nfs/share/ci-workloads/env-scripts/perf_trigger/profile/data")


def select_slices(profile, eta_dir):
    """Match the weighted selection in XiangShan's ckpt_select.py at 158bf783."""
    weights = json.loads(profile.weights.read_text())
    eta_path = eta_dir / f"{profile.weights.parent.parent.name}.json"
    if eta_path.exists():
        etas = json.loads(eta_path.read_text())
    else:
        print(
            f"{eta_path} does not exist, skipping ETA filtering",
            file=sys.stderr,
        )
        etas = {}

    groups = {}
    for workload, entry in weights.items():
        # Inputs such as gcc_s04 and gcc_s05 compete for one gcc slice.
        group = workload.partition("_")[0]
        candidates = groups.setdefault(group, [])
        timings = etas.get(workload, {})
        for point, weight in entry["points"].items():
            eta = timings.get(point, 0)
            if eta < 30_000:
                candidates.append((weight, workload, point, eta))

    selected = []
    for group, candidates in groups.items():
        if not candidates:
            raise ValueError(f"No eligible SPEC06 slice for {group}")
        _, workload, point, eta = max(candidates, key=lambda item: item[0])
        key = Path(workload) / point
        image = next((profile.root / key).glob("*.zstd"), None)
        if image is None:
            print(f"No checkpoint found for {key}, skipping", file=sys.stderr)
            continue
        if not image.is_file():
            raise ValueError(f"Invalid SPEC06 checkpoint: {image}")
        selected.append((eta, f"{workload}_{point} {key} 0 0 1 4"))
    if not selected:
        raise ValueError("No regular SPEC06 slices selected")
    # Launch the slowest slices first, preserving input order on ties.
    selected.sort(key=lambda item: item[0], reverse=True)
    return [row for _, row in selected]


if __name__ == "__main__":
    print(
        *select_slices(CATALOG["spec06-rva23-novec-gcc16-1.0c"], ETA_DIR),
        sep="\n",
    )
