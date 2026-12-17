"""Build a single-participant restorer from a private LibCheckpoint copy."""

import argparse
import hashlib
from pathlib import Path
import shutil
import subprocess
import tempfile


def build(source, output, prefix):
    source = source.resolve()
    if output.resolve().is_relative_to(source):
        raise ValueError("Keep the generated image outside the upstream tree")
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "LibCheckpoint"
        shutil.copytree(source, root, ignore=shutil.ignore_patterns(
            ".git", "build", "CONFIG.mk", "export_include", "*.pb.[ch]"))
        # The selected guest keeps its mhartid, stack, state slot and mtimecmp.
        # Hart 1 must be able to initialize BSS without waiting for hart 0.
        boot = root / "src/gcpt.c"
        data = boot.read_text()
        begin = data.index("  if (cpu_id == 0) {")
        end = data.index('  mt_printf("Hello, gcpt', begin)
        boot.write_text(data[:begin] + "  clear_bss();\n  mb();\n\n" + data[end:])
        decode = root / "src/decode_restore.c"
        data = decode.read_text()
        count = "int all_cpu_num         = *((uint64_t *)memlayout->csr_reserve);"
        if data.count(count) != 1:
            raise ValueError("Unrecognized LibCheckpoint restore barrier")
        decode.write_text(data.replace(count, """if (*((uint64_t *)memlayout->csr_reserve) != 2)
    nemu_signal(SHOULD_NOT_BE_HERE);
  int all_cpu_num = 1;"""))
        subprocess.run(["./configure", "--mode=dual_core"], cwd=root, check=True)
        make = ["make", "LDFLAGS=-no-pie -Wl,--build-id=none", f"CROSS_COMPILE={prefix}"]
        subprocess.run(make + ["src/checkpoint.pb.c"], cwd=root, check=True)
        subprocess.run(make + ["-j4"], cwd=root, check=True)
        # Only overlay the first MiB. Keep the embedded payload/SBI intact.
        blob = (root / "build/gcpt.bin").read_bytes()[:1 << 20]
        if len(blob) != 1 << 20 or not 0 < int.from_bytes(blob[4:8], "little") < len(blob):
            raise ValueError("Unexpected restorer size")
        output.parent.mkdir(exist_ok=True, parents=True)
        with output.open("xb") as stream:
            stream.write(blob)
        print(hashlib.sha256(blob).hexdigest(), output)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--cross-compile", default="riscv64-linux-gnu-")
    args = parser.parse_args()
    build(args.source, args.output, args.cross_compile)
