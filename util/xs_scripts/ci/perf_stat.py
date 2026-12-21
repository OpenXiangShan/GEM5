"""Run a gem5 config with perf counting the host instructions in simulation."""

import os
import runpy
import shutil
import subprocess
import sys
from pathlib import Path

from _m5 import event

simulate = event.simulate
output = Path("perf.csv")


def counted_simulate(*args, **kwargs):
    # perf attaches to gem5. Its helper signals readiness, then waits for
    # stdin to close when this event loop returns.
    cmd = [
        "perf",
        "stat",
        "-p",
        str(os.getpid()),
        "-e",
        "instructions:u",
        "-x",
        ";",
        "--no-big-num",
        "--append",
        "-o",
        str(output),
        "--",
        "sh",
        "-c",
        "echo ready; exec cat >/dev/null",
    ]
    with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as perf:
        ready = perf.stdout.readline() == b"ready\n"
        result = simulate(*args, **kwargs)
    if not ready or perf.returncode:
        output.unlink(missing_ok=True)
        event.simulate = simulate
    return result


if __name__ == "__m5_main__":
    output.unlink(missing_ok=True)
    if shutil.which("perf"):
        # m5.simulate() performs startup and resets stats before this call.
        event.simulate = counted_simulate
    config = sys.argv.pop(1)
    sys.argv[0] = config
    sys.path[0] = str(Path(config).parent)
    runpy.run_path(config, run_name="__m5_main__")
