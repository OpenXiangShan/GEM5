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

# A sample must never wake consumers or launch a shadow reference.
for mode in off sample; do
    flags=()
    if [[ $mode == sample ]]; then
        flags+=(--oracle-lvp-sample)
    fi
    "$gem5" --outdir="$out/$mode" configs/example/kmhv3.py \
        --mem-type=SimpleMemory --enable-difftest --enable-mem-dedup \
        --difftest-ref-so="$ref" "${flags[@]}" --raw-cpt \
        --generic-rv-cpt="$out/scalar.bin" --maxinsts=50000 \
        > "$out/$mode.log" 2>&1 || { tail -40 "$out/$mode.log"; exit 1; }
    grep -q 'because m5_exit instruction encountered' "$out/$mode.log"
done
python3 - "$out" <<'PY'
import csv
from pathlib import Path
import sys

root = Path(sys.argv[1])


def stats(mode):
    lines = (root / mode / "stats.txt").read_text().splitlines()
    return {parts[0]: parts[1] for line in lines if len(parts := line.split()) >= 2}


off, sample = stats("off"), stats("sample")
for key in ("simTicks", "simInsts", "system.cpu.numCycles"):
    assert off[key] == sample[key], key
for key in ("steps", "issued", "VPpredicted"):
    assert int(sample["system.cpu.valuePred." + key]) == 0, key
with (root / "sample" / "oracle_lvp_sample.csv").open() as stream:
    rows = list(csv.DictReader(stream))
counts = [int(row["commits"]) for row in rows]
assert counts == sorted(counts, reverse=True) and sum(counts) == 3073
assert len(rows) == len({row["pc"] for row in rows}) == 14
for row in rows:
    if int(row["commits"]) <= 128:
        assert int(row["samples"]) == 0 and row["constant_next_pct"] == ""
    else:
        assert 0 < int(row["samples"]) <= 128
        if float(row["constant_match_pct"]) == 100:
            assert float(row["constant_next_pct"]) == 100
        else:
            assert float(row["stride_match_pct"]) == 100
            assert float(row["stride_next_pct"]) == 100
print("sample passed with unchanged timing and 3073 retired loads")
PY

"${prefix}gcc" -nostdlib -static -fno-pic -march=rv64gc -mabi=lp64d \
    -Wl,-Ttext=0x80000000,--build-id=none,--no-relax \
    tests/test-progs/riscv-oracle-lvp/patterns.S -o "$out/patterns.elf"
"${prefix}objcopy" -O binary "$out/patterns.elf" "$out/patterns.bin"
"$gem5" --outdir="$out/patterns" configs/example/kmhv3.py \
    --mem-type=SimpleMemory --enable-difftest --enable-mem-dedup \
    --difftest-ref-so="$ref" --oracle-lvp-sample --oracle-lvp-window-size=8 \
    --raw-cpt --generic-rv-cpt="$out/patterns.bin" --maxinsts=50000 \
    > "$out/patterns.log" 2>&1 || { tail -40 "$out/patterns.log"; exit 1; }
grep -q 'because m5_exit instruction encountered' "$out/patterns.log"
python3 - "$out/patterns/oracle_lvp_sample.csv" <<'PY'
import csv
import sys

with open(sys.argv[1]) as stream:
    rows = list(csv.DictReader(stream))
assert all(r["commits"] == "24" and r["samples"] == "16" for r in rows)
constant, stride, periodic, unknown, change = rows
for row, pattern in ((constant, "constant"), (constant, "dominant"),
                     (stride, "stride"), (periodic, "periodic"),
                     (periodic, "low_cardinality"), (unknown, "unknown")):
    assert float(row[pattern + "_match_pct"]) == 100, row
    assert float(row[pattern + "_next_pct"]) == 100, row
assert periodic["context_next_pct"] == ""
assert float(periodic["context_match_pct"]) == 33.333333
assert float(change["low_cardinality_match_pct"]) == 6.25
assert float(change["low_cardinality_next_pct"]) == 0
assert stride["low_cardinality_next_pct"] == ""
assert constant["unknown_next_pct"] == ""
print("seven load patterns passed")
PY

# The fifth distinct value breaks the class after Rename. NEMU must still
# provide that value correctly. The next instance must be filtered out.
"$gem5" --outdir="$out/selected" configs/example/kmhv3.py \
    --mem-type=SimpleMemory --enable-difftest --enable-mem-dedup \
    --difftest-ref-so="$ref" --oracle-lvp --oracle-lvp-window-size=8 \
    --oracle-lvp-classes=low_cardinality,constant \
    --raw-cpt --generic-rv-cpt="$out/patterns.bin" --maxinsts=50000 \
    > "$out/selected.log" 2>&1 || { tail -40 "$out/selected.log"; exit 1; }
grep -q 'because m5_exit instruction encountered' "$out/selected.log"
python3 - "$out/selected" <<'PY'
from pathlib import Path
import csv
import sys

root = Path(sys.argv[1])
lines = (root / "stats.txt").read_text().splitlines()
stats = {p[0]: p[1] for line in lines if len(p := line.split()) >= 2}
for key, expected in (("eligibleLoads", 120), ("VPpredicted", 33), ("VPcorrected", 33)):
    assert int(stats["system.cpu.valuePred." + key]) == expected, key
with (root / "oracle_lvp_sample.csv").open() as stream:
    rows = list(csv.DictReader(stream))
assert float(rows[-1]["low_cardinality_next_pct"]) == 0
assert float(rows[0]["constant_next_pct"]) == 100
print("selective oracle passed with 33/120 loads predicted correctly")
PY

# Only the constant stream repeats its immediately preceding value.
"$gem5" --outdir="$out/last" configs/example/kmhv3.py \
    --mem-type=SimpleMemory --enable-difftest --enable-mem-dedup \
    --difftest-ref-so="$ref" --oracle-lvp --oracle-lvp-classes=last_value \
    --raw-cpt --generic-rv-cpt="$out/patterns.bin" --maxinsts=50000 \
    > "$out/last.log" 2>&1 || { tail -40 "$out/last.log"; exit 1; }
grep -q 'because m5_exit instruction encountered' "$out/last.log"
for stat in VPpredicted VPcorrected; do
    grep -Eq "^system.cpu.valuePred.$stat[[:space:]]+23[[:space:]]" "$out/last/stats.txt"
done
echo "perfect-confidence last value passed with 23 correct predictions"

# Three PCs: always constant, changes after 32 then stable, changes every 32.
"${prefix}gcc" -nostdlib -static -fno-pic -march=rv64gc -mabi=lp64d \
    -Wl,-Ttext=0x80000000,--build-id=none,--no-relax \
    tests/test-progs/riscv-oracle-lvp/windows.S -o "$out/windows.elf"
"${prefix}objcopy" -O binary "$out/windows.elf" "$out/windows.bin"
for mode in profile replay; do
    flags=(--oracle-lvp-window-size=32)
    if [[ $mode == replay ]]; then
        python3 util/xs_scripts/select_constant_windows.py \
            "$out/profile/oracle_lvp_windows.csv" "$out/windows.json"
        flags=(--oracle-lvp-window-size=512 --oracle-lvp-pc-windows="$out/windows.json")
    fi
    "$gem5" --outdir="$out/$mode" configs/example/kmhv3.py \
        --mem-type=SimpleMemory --enable-difftest --enable-mem-dedup \
        --difftest-ref-so="$ref" --oracle-lvp --oracle-lvp-classes=selective_constant \
        "${flags[@]}" --raw-cpt --generic-rv-cpt="$out/windows.bin" --maxinsts=400000 \
        > "$out/$mode.log" 2>&1 || { tail -40 "$out/$mode.log"; exit 1; }
    grep -q 'because m5_exit instruction encountered' "$out/$mode.log"
done
python3 - "$out" <<'PY'
import csv
import json
from pathlib import Path
import sys

root = Path(sys.argv[1])
for mode, expected in (("profile", 961), ("replay", 912)):
    with (root / mode / "oracle_lvp_windows.csv").open() as stream:
        rows = list(csv.DictReader(stream))
    pcs = sorted({r["pc"] for r in rows}, key=lambda s: int(s, 0))
    a, b, c = pcs
    assert json.loads((root / "windows.json").read_text()) == {a: 32, b: 64}
    counts = {(r["pc"], int(r["window"])): tuple(int(r[k]) for k in
              ("trials", "wrong", "broken")) for r in rows}
    assert counts[a, 512] == (8, 0, 0)
    for w in (32, 64, 128, 256):
        assert counts[a, w] == (512 - w, 0, 0)
    assert counts[b, 32] == (457, 1, 1)
    assert counts[b, 64] == (424, 0, 0)
    assert counts[c, 32] == (16, 16, 16)
    assert sum(int(r["trials"]) for r in rows if int(r["selected"])) == expected
    lines = (root / mode / "stats.txt").read_text().splitlines()
    stats = {p[0]: p[1] for line in lines if len(p := line.split()) >= 2}
    for key in ("VPpredicted", "VPcorrected"):
        assert int(stats["system.cpu.valuePred." + key]) == expected
    assert int(stats["system.cpu.commit.squashDueToValuePrediction"]) == 0
print("per-PC constant windows passed with thresholds 32, 64 and 512")
PY

# No PC has reached W512 by the reset. The PC map may only add predictions
# for instructions renamed in the measurement interval.
"$gem5" --outdir="$out/deferred" configs/example/kmhv3.py \
    --mem-type=SimpleMemory --enable-difftest --enable-mem-dedup \
    --difftest-ref-so="$ref" --oracle-lvp --oracle-lvp-classes=selective_constant \
    --oracle-lvp-window-size=512 --oracle-lvp-pc-windows="$out/windows.json" \
    --oracle-lvp-pc-after-warmup --warmup-insts-no-switch=1024 --raw-cpt \
    --generic-rv-cpt="$out/windows.bin" --maxinsts=400000 \
    > "$out/deferred.log" 2>&1 || { tail -40 "$out/deferred.log"; exit 1; }
grep -q 'because m5_exit instruction encountered' "$out/deferred.log"
python3 - "$out/deferred" <<'PY'
import csv
from pathlib import Path
import sys

root = Path(sys.argv[1])
_, warmup, roi = (root / "stats.txt").read_text().split("Begin Simulation Statistics")


def read(block, name):
    return next(int(p[1]) for line in block.splitlines()
                if (p := line.split()) and p[0] == "system.cpu.valuePred." + name)


assert read(warmup, "VPpredicted") == 0
with (root / "oracle_lvp_windows.csv").open() as stream:
    rows = [r for r in csv.DictReader(stream) if int(r["selected"])]
assert {int(r["window"]) for r in rows} == {32, 64, 512}
assert sum(int(r["trials"]) for r in rows if r["window"] == "512") == 8
assert sum(int(r["trials"]) for r in rows) == read(roi, "VPcorrected")
assert 8 < read(roi, "VPpredicted") == read(roi, "VPcorrected") < 912
print("W512 warmup and deferred PC windows passed")
PY

# Check both profile-only and active stride gates with identical W512 warmup.
"${prefix}gcc" -nostdlib -static -fno-pic -march=rv64gc -mabi=lp64d \
    -Wl,-Ttext=0x80000000,--build-id=none,--no-relax \
    tests/test-progs/riscv-oracle-lvp/stride.S -o "$out/stride.elf"
"${prefix}objcopy" -O binary "$out/stride.elf" "$out/stride.bin"
for w in 0 8; do
    "$gem5" --outdir="$out/stride$w" configs/example/kmhv3.py \
        --mem-type=SimpleMemory --enable-difftest --enable-mem-dedup \
        --difftest-ref-so="$ref" --oracle-lvp --oracle-lvp-classes=constant_stride \
        --oracle-lvp-window-size="$w" --warmup-insts-no-switch=512 --raw-cpt \
        --generic-rv-cpt="$out/stride.bin" --maxinsts=50000 \
        > "$out/stride$w.log" 2>&1 || { tail -40 "$out/stride$w.log"; exit 1; }
    grep -q 'because m5_exit instruction encountered' "$out/stride$w.log"
done
python3 - "$out" <<'PY'
import csv
from pathlib import Path
import sys

warmups = []
for w in (0, 8):
    path = Path(sys.argv[1]) / f"stride{w}"
    _, warmup, roi = (path / "stats.txt").read_text().split("Begin Simulation Statistics")
    def stat(block, key):
        return next(int(p[1]) for line in block.splitlines()
                    if (p := line.split()) and p[0] == "system.cpu." + key)

    warmups.append(stat(warmup, "numCycles"))
    assert stat(warmup, "valuePred.VPpredicted") == 0
    with (path / "oracle_lvp_stride.csv").open() as stream:
        rows = list(csv.DictReader(stream))
    base = [r for r in rows if r["pattern"] == "constant"]
    assert len(base) == 1 and int(base[0]["trials"]) == 8
    assert all(int(r["selected"]) == (r["pattern"] == "constant" or
                                      int(r["window"]) == w) for r in rows)
    predicted = sum(int(r["trials"]) for r in rows if int(r["selected"]))
    assert predicted == stat(roi, "valuePred.VPpredicted") == stat(roi, "valuePred.VPcorrected")
    assert stat(roi, "commit.squashDueToValuePrediction") == 0
    pos, neg, broken, tight = sorted((r for r in rows if r["window"] == "8"),
                                     key=lambda r: int(r["pc"], 0))
    for r in (pos, neg):
        assert int(r["trials"]) > 400
        assert all(int(r[k]) == 0 for k in ("in_flight", "wrong", "broken"))
    assert int(broken["wrong"]) == int(broken["broken"]) == 1
    assert int(tight["one_step_wrong"]) == int(tight["in_flight"]) > 0
    assert int(tight["wrong"]) == int(tight["broken"]) == 0
assert warmups[0] == warmups[1]
print("W512 plus stride passed with warmup, phase change and concurrent loads")
PY

# Two disjoint training profiles. The held-out point must not select itself.
python3 - "$out" <<'PY'
import csv
from pathlib import Path
import sys

root = Path(sys.argv[1])
archive = root / 'stride-cv'
archive.mkdir(exist_ok=True)
with (root / 'stride0/oracle_lvp_stride.csv').open() as stream:
    rows = list(csv.DictReader(stream))
pcs = sorted({r['pc'] for r in rows if r['pattern'] == 'stride'}, key=lambda pc: int(pc, 0))
(archive / 'checkpoints.lst').write_text('toy_1 toy/1\ntoy_2 toy/2\nsolo_3 solo/3\n')
for point, targets in [('toy_1', pcs[:1]), ('toy_2', pcs[1:]), ('solo_3', pcs)]:
    dst = archive / 'spec_all' / point / 'm5out'
    dst.mkdir(parents=True, exist_ok=True)
    (dst.parent / 'completed').touch()
    with (dst / 'oracle_lvp_stride.csv').open('w') as stream:
        writer = csv.DictWriter(stream, fieldnames=rows[0])
        writer.writeheader()
        writer.writerows(r for r in rows if r['pc'] in targets)
PY
python3 util/xs_scripts/select_stride_windows.py "$out/stride-cv" "$out/stride-maps"
"$gem5" --outdir="$out/stride-map" configs/example/kmhv3.py \
    --mem-type=SimpleMemory --enable-difftest --enable-mem-dedup \
    --difftest-ref-so="$ref" --oracle-lvp --oracle-lvp-classes=constant_stride \
    --oracle-lvp-window-size=0 --oracle-lvp-pc-windows="$out/stride-maps/toy_1.json" \
    --warmup-insts-no-switch=512 --raw-cpt --generic-rv-cpt="$out/stride.bin" \
    --maxinsts=50000 > "$out/stride-map.log" 2>&1 || { tail -40 "$out/stride-map.log"; exit 1; }
grep -q 'because m5_exit instruction encountered' "$out/stride-map.log"
python3 - "$out" <<'PY'
import csv
import json
from pathlib import Path
import sys

root = Path(sys.argv[1])
maps = root / "stride-maps"
with (root / "stride-map/oracle_lvp_stride.csv").open() as stream:
    rows = list(csv.DictReader(stream))
pos, neg, broken, tight = sorted({r["pc"] for r in rows if r["pattern"] == "stride"},
                                 key=lambda pc: int(pc, 0))
assert json.loads((maps / "toy_1.json").read_text()) == {neg: 128, tight: 128}
assert json.loads((maps / "toy_2.json").read_text()) == {pos: 128}
assert json.loads((maps / "solo_3.json").read_text()) == {}
for row in rows:
    assert int(row["selected"]) == (row["pattern"] == "constant" or
                                    (row["pc"] in (neg, tight) and row["window"] == "128"))
expected = sum(int(r["trials"]) for r in rows if int(r["selected"]))
roi = (root / "stride-map/stats.txt").read_text().split("Begin Simulation Statistics")[-1]
for key in ("VPpredicted", "VPcorrected"):
    assert expected == next(int(p[1]) for line in roi.splitlines()
                            if (p := line.split()) and p[0] == "system.cpu.valuePred." + key)
print("Held-out stride maps passed with an unseen PC and a single-slice benchmark")
PY

for mode in perfect_context context_change perfect_stride; do
    name=context
    if [[ $mode == perfect_stride ]]; then name=stride; fi
    "${prefix}gcc" -nostdlib -static -fno-pic -march=rv64gc -mabi=lp64d \
        -Wl,-Ttext=0x80000000,--build-id=none,--no-relax \
        "tests/test-progs/riscv-oracle-lvp/$name.S" -o "$out/$name.elf"
    "${prefix}objcopy" -O binary "$out/$name.elf" "$out/$name.bin"
    "$gem5" --outdir="$out/$mode" configs/example/kmhv3.py \
        --mem-type=SimpleMemory --enable-difftest --enable-mem-dedup \
        --difftest-ref-so="$ref" --oracle-lvp --oracle-lvp-classes="$mode" \
        --warmup-insts-no-switch=512 --oracle-lvp-window-size=128 --raw-cpt --generic-rv-cpt="$out/$name.bin" \
        --maxinsts=50000 > "$out/$mode.log" 2>&1 || { tail -40 "$out/$mode.log"; exit 1; }
    grep -q 'because m5_exit instruction encountered' "$out/$mode.log"
done
python3 - "$out" <<'PY'
import csv
from pathlib import Path
import sys

for mode in ("perfect_context", "context_change", "perfect_stride"):
    path = Path(sys.argv[1]) / mode
    with (path / "oracle_lvp_successor.csv").open() as stream:
        rows = list(csv.DictReader(stream))
    assert sum(int(r["issued"]) for r in rows if r["kind"] == "base") == 8
    for row in rows:
        skip = mode == "context_change" and row["kind"] == "same"
        assert int(row["issued"]) == (0 if skip else int(row["hits"]))
    changes = [r for r in rows if r["kind"] == "change"]
    assert len(changes) == (4 if mode == "perfect_stride" else 3)
    assert sum(int(r["trials"]) - int(r["hits"]) for r in changes) == (
        2 if mode == "perfect_stride" else 1)
    assert min(int(r["hits"]) for r in changes) > 350
    roi = (path / "stats.txt").read_text().split("Begin Simulation Statistics")[-1]
    stats = {p[0]: p[1] for line in roi.splitlines() if len(p := line.split()) >= 2}
    for key in ("VPpredicted", "VPcorrected"):
        assert sum(int(r["issued"]) for r in rows) == int(stats["system.cpu.valuePred." + key])
    assert int(stats["system.cpu.commit.squashDueToValuePrediction"]) == 0
print("Perfect confidence passed for stride, context and context changes")
PY

# A one-off change at the end of a recurring sequence must cause a redirect.
for threshold in 0 32 512; do
    dir="$out/finite-$threshold"
    "$gem5" --outdir="$dir" configs/example/kmhv3.py \
        --mem-type=SimpleMemory --enable-difftest --enable-mem-dedup \
        --difftest-ref-so="$ref" --enable-value-prediction \
        --lvp-context-threshold="$threshold" --warmup-insts-no-switch=512 \
        --raw-cpt --generic-rv-cpt="$out/context.bin" --maxinsts=50000 \
        > "$dir.log" 2>&1 || { tail -40 "$dir.log"; exit 1; }
    grep -q 'because m5_exit instruction encountered' "$dir.log"
    python3 - "$dir/stats.txt" "$threshold" <<'PY'
from pathlib import Path
import sys

roi = Path(sys.argv[1]).read_text().split("Begin Simulation Statistics")[-1]
s = {p[0]: p[1] for line in roi.splitlines() if len(p := line.split()) >= 2}
n, h = (int(s["system.cpu.valuePred.predictors." + k])
        for k in ("contextIssued", "contextCorrect"))
flush = int(s["system.cpu.commit.squashDueToValuePrediction"])
if sys.argv[2] == "32":
    assert n > 200 and n - h == flush == 1
else:
    assert n == h == flush == 0
PY
done

# Period 3, a broken final element, repeated values, and overlapping loads.
for mode in period_pattern period_perfect period_change; do
    dir="$out/$mode"
    "$gem5" --outdir="$dir" configs/example/kmhv3.py \
        --mem-type=SimpleMemory --enable-difftest --enable-mem-dedup \
        --difftest-ref-so="$ref" --oracle-lvp --oracle-lvp-classes="$mode" \
        --oracle-lvp-window-size=128 --oracle-lvp-period-matches=32 \
        --warmup-insts-no-switch=0 --raw-cpt --generic-rv-cpt="$out/context.bin" \
        --maxinsts=50000 > "$dir.log" 2>&1 || { tail -40 "$dir.log"; exit 1; }
    grep -q 'because m5_exit instruction encountered' "$dir.log"
done
python3 - "$out" <<'PY'
import csv
from pathlib import Path
import sys

for mode in ("period_pattern", "period_perfect", "period_change"):
    path = Path(sys.argv[1]) / mode
    with (path / "oracle_lvp_successor.csv").open() as stream:
        rows = list(csv.DictReader(stream))
    assert sum(int(r["issued"]) for r in rows if r["kind"] == "base") == 8
    changes = sorted((r for r in rows if r["kind"] == "change"),
                     key=lambda r: int(r["pc"], 0))
    stable, broken, tight = changes
    assert int(stable["trials"]) == int(stable["hits"]) == 520 - 3 - 32
    assert int(broken["trials"]) == int(broken["hits"]) + 1 == 485
    assert int(tight["trials"]) == int(tight["hits"]) > 400
    for r in rows:
        expected = r["trials"] if mode == "period_pattern" else r["hits"]
        if mode == "period_change" and r["kind"] == "same":
            expected = "0"
        assert r["issued"] == expected
    roi = (path / "stats.txt").read_text().split("Begin Simulation Statistics")[-1]
    stats = {p[0]: p[1] for line in roi.splitlines() if len(p := line.split()) >= 2}
    for key in ("VPpredicted", "VPcorrected"):
        assert sum(int(r["issued"]) for r in rows) == int(stats["system.cpu.valuePred." + key])
    assert int(stats["system.cpu.commit.squashDueToValuePrediction"]) == 0
print("Shared period passed with phase alignment and pattern break")
PY

# Verify phase advancement across overlapping loads and real misprediction recovery.
for mode in 32 512 filtered credit shadow; do
    dir="$out/period-$mode"
    threshold=$mode
    extra=()
    if [[ $mode == filtered ]]; then
        threshold=32
        extra=(--lvp-period-perfect)
    elif [[ $mode == shadow ]]; then
        threshold=32
        extra=(--lvp-period-shadow)
    elif [[ $mode == credit ]]; then
        threshold=32
        extra=(--lvp-period-penalty=128)
    fi
    "$gem5" --outdir="$dir" configs/example/kmhv3.py \
        --mem-type=SimpleMemory --enable-difftest --enable-mem-dedup \
        --difftest-ref-so="$ref" --enable-value-prediction \
        --lvp-period-threshold="$threshold" "${extra[@]}" --warmup-insts-no-switch=512 \
        --raw-cpt --generic-rv-cpt="$out/context.bin" --maxinsts=50000 \
        > "$dir.log" 2>&1 || { tail -40 "$dir.log"; exit 1; }
    grep -q 'because m5_exit instruction encountered' "$dir.log"
    python3 - "$dir/stats.txt" "$mode" <<'PY'
from pathlib import Path
import sys

roi = Path(sys.argv[1]).read_text().split("Begin Simulation Statistics")[-1]
s = {p[0]: p[1] for line in roi.splitlines() if len(p := line.split()) >= 2}
child = "periodSource" if sys.argv[2] in ("filtered", "shadow") else "predictors"
n, h = (int(s[f"system.cpu.valuePred.{child}." + k])
        for k in ("periodIssued", "periodCorrect"))
flush = int(s["system.cpu.commit.squashDueToValuePrediction"])
if sys.argv[2] in ("32", "shadow"):
    assert n > 1700 and n - h == flush == 1
elif sys.argv[2] == "filtered":
    assert n == h > 1700 and flush == 0
elif sys.argv[2] == "credit":
    assert 1200 < n < 1400 and n - h == flush == 1
else:
    assert n == h == flush == 0
PY
done
echo "Finite period prediction and recovery passed"

# Force Periodic to abstain. Validate both load-path tables and trace accounting.
for mode in direct associative; do
    dir="$out/path-$mode"
    extra=()
    if [[ $mode == associative ]]; then
        extra=(--lvp-path-associative)
    fi
    "$gem5" --outdir="$dir" --debug-flags=LVPCommit --debug-file=loads.txt \
        configs/example/kmhv3.py --mem-type=SimpleMemory --enable-difftest \
        --enable-mem-dedup --difftest-ref-so="$ref" --enable-value-prediction \
        --lvp-period-threshold=2048 --lvp-path-threshold=32 "${extra[@]}" \
        --warmup-insts-no-switch=512 --raw-cpt --generic-rv-cpt="$out/context.bin" \
        --maxinsts=50000 > "$dir.log" 2>&1 || { tail -40 "$dir.log"; exit 1; }
    grep -q 'because m5_exit instruction encountered' "$dir.log"
    python3 - "$dir" <<'PY'
from pathlib import Path
import re
import sys

path = Path(sys.argv[1])
raw = (path / "stats.txt").read_text()
roi = raw.split("Begin Simulation Statistics")[-1]
s = {p[0]: p[1] for line in roi.splitlines() if len(p := line.split()) >= 2}
prefix = "system.cpu.valuePred.predictors."
assert int(s[prefix + "pathIssued"]) == int(s[prefix + "pathCorrect"]) > 400
assert int(s[prefix + "periodIssued"]) == 0
n = sum(map(int, re.findall(r"^system\.cpu\.valuePred\.VPsupported\s+(\d+)", raw, re.M)))
rows = [line.split() for line in (path / "loads.txt").read_text().splitlines()
        if re.match(r"^\d+ \d+ ", line)]
assert len(rows) == n and all(len(r) == 7 and int(r[0]) < int(r[1]) for r in rows)
PY
done
echo "Load path prediction and commit trace accounting passed"
