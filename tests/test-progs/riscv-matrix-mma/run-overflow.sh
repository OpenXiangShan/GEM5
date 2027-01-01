#!/usr/bin/env bash
# Run with the Matrix build and the Matrix NEMU shared library.
set -euo pipefail
if [[ $# != 2 ]]; then
    echo "Usage: $0 GEM5 OUTPUT_DIR" >&2
    exit 2
fi
gem5=$(realpath "$1")
out=$(realpath -m "$2")
: "${NEMU_HOME:?Set NEMU_HOME to the Matrix NEMU build}"
here=$(cd "$(dirname "$0")" && pwd)
config=$here/../../../configs/example/kmhv2.py
unset GEM5_MATRIX_TEST_FAULT
ulimit -c 0

simulate() {
    local image=$1 dir=$2
    mkdir -p "$dir"
    "$gem5" --listener-mode=off -d "$dir/m5out" "$config" \
        --matrix --classic-l2 --raw-cpt --generic-rv-cpt="$image" \
        --mem-type=SimpleMemory --mem-size=512MB --warmup-insts-no-switch=0 \
        --abs-max-tick=150000000 --enable-difftest \
        --difftest-ref-so="$NEMU_HOME/build/riscv64-nemu-interpreter-so" > "$dir/run.log" 2>&1
}

for sat in 0 1; do
    for delta in 1 -1; do
        dir="$out/sat$sat/delta$delta"
        mkdir -p "$dir"
        riscv64-linux-gnu-as -march=rv64im_zicsr -mabi=lp64 \
            --defsym MSATEN="$sat" --defsym DELTA="$delta" \
            -o "$dir/guest.o" "$here/overflow.S"
        riscv64-linux-gnu-ld -Ttext=0x80000000 -o "$dir/guest.elf" "$dir/guest.o"
        riscv64-linux-gnu-objcopy -O binary "$dir/guest.elf" "$dir/guest.bin"
        simulate "$dir/guest.bin" "$dir"
        grep -q 'because m5_exit instruction encountered' "$dir/run.log"
        grep -Eq 'MatrixDiff .* mma=1 ' "$dir/run.log"
        echo "PASS MSATEN=$sat delta=$delta"
    done
done

# Flip bit zero of the positive overflow result before CUTE writes it back.
dir="$out/inject-mma"
if GEM5_MATRIX_TEST_FAULT=mma simulate "$out/sat1/delta1/guest.bin" "$dir"; then
    echo "Difftest accepted the injected MMA result" >&2
    exit 1
fi
grep 'Matrix MMA mismatch' "$dir/run.log" | \
    grep -F 'sat=1 element=(0,0) expected=0x80000000 actual=0x80000001'
echo "PASS difftest rejected the injected MMA result"
