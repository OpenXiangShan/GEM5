"""Write the regular GCC16 SPEC06 PR workload list using XiangShan's selector."""

import json
from pathlib import Path
import subprocess
import sys

from .benchmarks import CATALOG


ETA_DIR = "/nfs/share/ci-workloads/env-scripts/perf_trigger/profile/data"


if __name__ == "__main__":
    profile = CATALOG["spec06-rva23-novec-gcc16-1.0c"]
    cmd = [
        sys.executable,
        "ckpt_select.py",
        "--profile",
        ETA_DIR,
        "--eta-threshold",
        "30000",
        "--weighted",
        f":{profile.weights}",
    ]
    points = json.loads(subprocess.check_output(cmd))
    if not points:
        raise ValueError("No regular SPEC06 slices selected")
    for point in points:
        workload, number = point["name"], point["point"]
        key = Path(workload) / number
        image = Path(point["path"])
        if image.parent != profile.root / key or not image.is_file():
            raise ValueError(
                f"Missing or unexpected SPEC06 checkpoint: {image}"
            )
        print(f"{workload}_{number} {key} 0 0 1 4")
