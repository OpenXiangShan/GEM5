#!/usr/bin/env bash
# Build and test a separate library. The source checkout can be read-only.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
src=${1:-"$here/DRAMsim3"}
out=${2:-"$here/../../build/dramsim3-host"}
mkdir -p "$out"
out=$(cd "$out" && pwd -P)
src=$(cd "$src" && pwd -P)
if [[ "$src" == "$out" ]]; then
    echo "Choose a separate output directory" >&2
    exit 1
fi
test -r "$src/libdramsim3.so" || {
    echo "Build the stock DRAMsim3 library in $src first" >&2
    exit 1
}
work=$(mktemp -d "$out/work.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT
cp -R "$src"/{CMakeLists.txt,LICENSE,ext,src,tests} "$work/"
# Patches target umd-memsys/DRAMsim3 at 29817593b3389f1337235d63cac515024ab8fd6e.
applied=false
for name in queues counters; do
    file="$here/host-$name.patch"
    if [[ -f "$file" ]]; then
        patch -d "$work" -p1 -F0 --batch --forward < "$file"
        applied=true
    fi
done
if [[ "$applied" != true ]]; then
    echo "Missing DRAMsim3 optimization patch" >&2
    exit 1
fi
cmake -S "$work" -B "$work/build" -DCMAKE_BUILD_TYPE=Release
cmake --build "$work/build" --target dramsim3 -j "${JOBS:-8}"

"${CXX:-c++}" -std=c++17 -O3 -I"$src/src" "$here/host_speed_test.cc" \
    -L"$src" -ldramsim3 -o "$work/test"
config="$here/xiangshan_configs/xiangshan_DDR4_8Gb_x8_3200_2ch.ini"
for period in 0 64 1; do
    for mode in stock patched; do
        lib="$src"
        if [[ "$mode" == patched ]]; then
            lib="$work"
        fi
        dir="$work/$period-$mode"
        mkdir "$dir"
        (cd "$dir" && LD_LIBRARY_PATH="$lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
            "$work/test" "$config" 1800000 "$period" > result)
        test -s "$dir/dramsim3.json"
    done
    diff -rq "$work/$period-stock" "$work/$period-patched"
done
install -m 755 "$work/libdramsim3.so" "$out/libdramsim3.so"
echo "Verified DRAMsim3 library in $out"
