#!/usr/bin/env bash
# Run from the repository root. Keep the logs under the selected output path.
set -euo pipefail
out=${1:-build/oracle-lvp-test}
gem5=${GEM5_BIN:-build/RISCV/gem5.opt}
prefix=${CROSS_COMPILE:-riscv64-linux-gnu-}
mkdir -p "$out"
ref=${GCBV_REF_SO:-$(python3 util/nemu_ref/resolve.py normal-dedup)}

run_case() {
    local name=$1 expected=$2
    "${prefix}gcc" -nostdlib -static -fno-pic -march=rv64gc -mabi=lp64d \
        -Wl,-Ttext=0x80000000,--build-id=none,--no-relax \
        "tests/test-progs/riscv-oracle-lvp/$name.S" -o "$out/$name.elf"
    "${prefix}objcopy" -O binary "$out/$name.elf" "$out/$name.bin"
    "$gem5" --outdir="$out/$name" configs/example/kmhv3.py \
        --mem-type=SimpleMemory --enable-difftest --enable-mem-dedup \
        --difftest-ref-so="$ref" --oracle-lvp --raw-cpt \
        --generic-rv-cpt="$out/$name.bin" --maxinsts=50000 \
        > "$out/$name.log" 2>&1 || { tail -40 "$out/$name.log"; return 1; }
    grep -q 'because m5_exit instruction encountered' "$out/$name.log"
    python3 - "$out/$name/stats.txt" "$expected" "$name" <<'PY'
import sys

path, expected, name = sys.argv[1:]
with open(path) as stats:
    counts = {fields[0]: fields[1] for line in stats
              if (fields := line.split()) and fields[0].startswith("system.cpu.")}
for key in ("VPsupported", "eligibleLoads", "VPpredicted", "VPcorrected"):
    value = counts["system.cpu.valuePred." + key]
    if value != expected:
        sys.exit(f"{name} {key} expected {expected}, got {value}")
if int(counts["system.cpu.commit.squashDueToValuePrediction"]):
    sys.exit(f"{name} unexpected VP redirect")
if name == "scalar" and not int(counts["system.cpu.valuePred.wrongPathLoads"]):
    sys.exit("scalar did not exercise wrong-path suppression")
if name == "trap" and not int(counts["system.cpu.valuePred.memorySyncs"]):
    sys.exit("trap did not exercise memory resynchronization")
print(f"{name} passed with {expected} correct predictions")
PY
}

run_case scalar 3073
run_case atomic 62
run_case trap 2
