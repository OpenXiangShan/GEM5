"""Run the prebuilt two-hart corpus with the upstream XS-GEM5 checker."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import mmap
from pathlib import Path
import subprocess
import tempfile
import threading

from check import check_observations  # litmus-tests-riscv/platforms/xs-gem5

failure_lock = threading.Lock()


def failure_excerpt(log):
    # Keep the last UART marker and attached host output, even if a long
    # traceback follows. Avoid copying a large timeout log into memory.
    if not log.stat().st_size:
        return b""
    with log.open("rb") as stream:
        with mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
            marker = data.rfind(b"LITMUS_")
            if marker < 0:
                return data[-1024:]
            start = data.find(b"LITMUS_", max(0, marker - 512))
            return data[start : marker + 512]


def run_image(gem5, corpus, image, model, topology):
    with tempfile.TemporaryDirectory(prefix="gem5-litmus-") as work:
        log = Path(work) / "sim.log"
        command = [
            gem5,
            "--listener-mode=off",
            f"--outdir={work}",
            "configs/example/smt_idealkmhv3.py",
            "--raw-cpt",
            f"--generic-rv-cpt={corpus / image}",
            "--disable-difftest",
            "--mem-type=SimpleMemory",
            "--mem-size=16GB",
            "--maxinsts=5000000",
            "--abs-max-tick=10000000000",
        ]
        if topology == "spmt":
            command.append("--enable-spmt")
        try:
            with log.open("w") as stream:
                process = subprocess.run(
                    command,
                    stdout=stream,
                    stderr=subprocess.STDOUT,
                    # Allow for contention with SPEC simulations on shared CI hosts.
                    timeout=300,
                )
            text = log.read_text(errors="replace")
            if (
                process.returncode
                or "because m5_exit instruction encountered" not in text
            ):
                reason = f"incomplete simulation (exit {process.returncode})"
            else:
                result = check_observations(text, model, 32)
                if result["status"] == "pass":
                    return True
                reason = str(result)
        except subprocess.TimeoutExpired:
            reason = "simulation timed out"
        except ValueError as error:
            reason = str(error)
        label = f"{topology} {image}"
        message = f"FAIL {label}: {reason}"
        try:
            message += f"\nConsole {label}: {failure_excerpt(log)!r}"
        except (OSError, ValueError):
            # Keep the original failure even if the log cannot be mapped.
            pass
        with failure_lock:
            print(message, flush=True)
        return False


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("gem5", type=Path)
    parser.add_argument("corpus", type=Path)
    parser.add_argument("--jobs", type=int, default=64)
    args = parser.parse_args()
    images = json.loads((args.corpus / "manifest.json").read_text())
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        futures = [
            pool.submit(
                run_image,
                args.gem5,
                args.corpus,
                image,
                model,
                topology,
            )
            for image, model in images.items()
            for topology in ("smt", "spmt")
        ]
        passed = sum(future.result() for future in futures)
    print(f"{passed}/{len(futures)} RVWMO simulations passed", flush=True)
    return 0 if futures and passed == len(futures) else 1


if __name__ == "__main__":
    raise SystemExit(main())
