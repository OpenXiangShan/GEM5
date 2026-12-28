#!/bin/bash

function checkForVariable() {
    local env_var=
    env_var=$(declare -p "$1")
    if !  [[ -v $1 && $env_var =~ ^declare\ -x ]]; then
        echo "$1 environment variable is not defined, please define!"
        exit 1
    else
        var_value=$(echo $env_var | cut -d'=' -f2)
        echo "\$$1 environment variable is $var_value"
    fi
}

function check() {
    if [ $1 -ne 0 ]; then
        echo FAIL
        exit 1
    fi
}

load=$(cat /proc/loadavg | awk '{print $2}' | cut -d. -f1)
build_threads=${build_threads:-$(( $(nproc) - $load ))}

# locate GEM5
script_dir="$( cd -- "$(dirname "$0")" >/dev/null 2>&1 ; pwd -P )"
gem5_home=$(realpath $script_dir/../..)
echo $script_dir
echo $gem5_home

# check checkpoint used for pgo profiling
export GEM5_PGO_CPT=/nfs/home/share/gem5_ci/checkpoints/coremark-riscv64-xs.bin
checkForVariable GEM5_PGO_CPT

# This diagnostic branch runs every backend on a binary with MCSim linked.
# Keep the standard CoreMark PGO training run and default memory selection.
model="$gem5_home/ext/mcsim/MCSim"
pin=b26b9bbb4e1b80e773432ac84d048ca955ec028f
git -C "$gem5_home" submodule update --init -- ext/mcsim/MCSim
check $?
actual_pin=$(git -C "$model" rev-parse HEAD)
check $?
if [[ "$actual_pin" != "$pin" ]]; then
    printf 'Expected MCSim %s, got %s\n' "$pin" "$actual_pin" >&2
    exit 1
fi
printf 'MCSim commit: %s\n' "$actual_pin"
make -C "$model" -j "$build_threads" CXX=clang++ verilator-lib
check $?
sha256sum "$model/build-verilator-lib/libmcsim.a"
check $?

# This experiment uses the existing read-only Baiyang validation bundle.
baiyang=/nfs/home/luchao/ddr_project/review/baiyang/final/bundle
export GIT_CONFIG_COUNT=1
export GIT_CONFIG_KEY_0=safe.directory
export GIT_CONFIG_VALUE_0="$baiyang/YuQuan"
runtime=/nfs/home/luchao/mcsim_gem5_project/results/yuquan-mcsim-controlled/verilator-5.052-runtime
(cd "$runtime" && sha256sum --quiet -c SHA256SUMS)
check $?
sha256sum "$runtime/SHA256SUMS"
check $?
cat "$baiyang/model/provenance.txt"
check $?
sha256sum "$baiyang/model/VYuQuanDualChannel__ALL.a"
check $?

# build gem5 with pgo instrumentation
CC=clang CXX=clang++ scons build/RISCV/gem5.fast -j $build_threads --gold-linker MCSIM_DIR="$model" BAIYANG_DIR="$baiyang" BAIYANG_VERILATOR_RUNTIME="$runtime" --pgo-prof
check $?

# run gem5 with pgo instrumentation
mkdir -p llvm-pgo
cd llvm-pgo

# run gem5 and let it to generate profile here
export LLVM_PROFILE_FILE=$(pwd)/default.profraw

$gem5_home/build/RISCV/gem5.fast \
     $gem5_home/configs/example/idealkmhv3.py \
     --raw-cpt \
     --generic-rv-cpt=$GEM5_PGO_CPT
check $?

# TODO: only one profile file is generated, provide multiple
llvm-profdata merge default.profraw --output=gem5_single.profdata
check $?

cd ..

# build gem5 with pgo instrumentation
CC=clang CXX=clang++ scons build/RISCV/gem5.fast -j $build_threads --gold-linker MCSIM_DIR="$model" BAIYANG_DIR="$baiyang" BAIYANG_VERILATOR_RUNTIME="$runtime" --pgo-use=llvm-pgo/gem5_single.profdata
check $?

sha256sum "$gem5_home/build/RISCV/gem5.fast"
check $?

printf "PGO build is done!\n"
