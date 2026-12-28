#!/bin/bash
set -euo pipefail

function checkForVariable() {
    local env_var=
    env_var=$(declare -p "$1")
    if ! [[ -v $1 && $env_var =~ ^declare\ -x ]]; then
        echo "$1 environment variable is not defined, please define!"
        exit 1
    else
        var_value=$(echo "$env_var" | cut -d'=' -f2)
        echo "\$$1 environment variable is $var_value"
    fi
}

function check() {
    if [ "$1" -ne 0 ]; then
        echo FAIL
        exit 1
    fi
}

load=$(awk '{print $2}' /proc/loadavg | cut -d. -f1)
default_threads=$(( $(nproc) - load ))
if [ "$default_threads" -lt 1 ]; then
    default_threads=1
fi
build_threads=${build_threads:-$default_threads}

# locate GEM5
script_dir="$( cd -- "$(dirname "$0")" >/dev/null 2>&1 ; pwd -P )"
gem5_home=$(realpath "$script_dir/../..")
echo "$script_dir"
echo "$gem5_home"

# check checkpoint used for pgo profiling
export GEM5_PGO_CPT=${GEM5_PGO_CPT:-/nfs/home/share/gem5_ci/checkpoints/coremark-riscv64-xs.bin}
checkForVariable GEM5_PGO_CPT

# Select linker (prefer mold for fast ThinLTO links, fallback to gold)
if [ -n "${GEM5_PGO_LINKER:-}" ]; then
    pgo_linker="$GEM5_PGO_LINKER"
elif command -v mold >/dev/null 2>&1; then
    pgo_linker="mold"
else
    pgo_linker="gold"
fi

# Select target microarchitecture: default to portable znver2 in CI pools,
# native on standalone hosts unless overridden via GEM5_PGO_MARCH.
if [ -n "${GEM5_PGO_MARCH:-}" ]; then
    pgo_march="$GEM5_PGO_MARCH"
elif [ "${GITHUB_ACTIONS:-}" = "true" ]; then
    pgo_march="znver2"
else
    pgo_march="native"
fi

pgo_lto_flag=()
if [ "${GEM5_PGO_LTO:-1}" != "0" ]; then
    pgo_lto_flag=(--with-lto)
fi

scons_extra=()
if [ ! -t 0 ]; then
    scons_extra+=(--ignore-style)
fi

# Raise open-file limit for parallel ThinLTO linking with mold.
ulimit -n 65536 2>/dev/null || true

pgo_dir=$(realpath -m "${GEM5_PGO_DIR:-$PWD/llvm-pgo}")
prof_root=$(realpath -m "${GEM5_PGO_PROF_ROOT:-$PWD/build_pgo_prof}")
prof_bin="${prof_root}/build/RISCV/gem5.fast"
final_bin="${GEM5_PGO_TARGET:-build/RISCV/gem5.fast}"
pgo_config="${GEM5_PGO_CONFIG:-$gem5_home/configs/example/idealkmhv3.py}"

mkdir -p "$pgo_dir" "$prof_root"
rm -f "$pgo_dir"/*.profraw "$pgo_dir/gem5_single.profdata"

echo "PGO settings: linker=$pgo_linker march=$pgo_march lto=${GEM5_PGO_LTO:-1} threads=$build_threads"

# 1. Build gem5 with PGO instrumentation (without LTO to keep stage-1 build fast)
CC=clang CXX=clang++ scons "$prof_bin" -j "$build_threads" \
    --linker="$pgo_linker" --native-opt --march="$pgo_march" \
    --pgo-prof --pgo-dir="$pgo_dir" "${scons_extra[@]}"
check $?

# 2. Run instrumented gem5 on the training workload
pushd "$pgo_dir" >/dev/null
export LLVM_PROFILE_FILE="$pgo_dir/default.profraw"

"$prof_bin" \
    "$pgo_config" \
    --raw-cpt \
    --generic-rv-cpt="$GEM5_PGO_CPT"
check $?

# 3. Merge collected profile data
llvm-profdata merge "$pgo_dir"/*.profraw --output="$pgo_dir/gem5_single.profdata"
check $?
popd >/dev/null

# 4. Build final PGO + ThinLTO + native-opt gem5.fast
CC=clang CXX=clang++ scons "$final_bin" -j "$build_threads" \
    --linker="$pgo_linker" "${pgo_lto_flag[@]}" \
    --native-opt --march="$pgo_march" \
    --pgo-use="$pgo_dir/gem5_single.profdata" "${scons_extra[@]}"
check $?

printf "PGO build is done! Output: %s\n" "$final_bin"
