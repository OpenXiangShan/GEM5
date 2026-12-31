#!/bin/bash
set -euo pipefail

cd "$(dirname "$0")/../.."
export GEM5_HOME="$PWD" CC=clang CXX=clang++

# Local builds expire after 48 hours. CI refreshes its cache on a schedule.
mode=${GEM5_PGO_MODE:-auto}
case "$mode" in
    auto|use-cache|refresh|profile-only) ;;
    *) echo "Invalid GEM5_PGO_MODE: $mode" >&2; exit 1 ;;
esac

load=$(cut -d' ' -f2 /proc/loadavg)
threads=$(( $(nproc) - ${load%.*} ))
threads=${build_threads:-$(( threads > 0 ? threads : 1 ))}
linker=gold
if command -v mold >/dev/null; then linker=mold; fi
march=native
if [[ ${GITHUB_ACTIONS:-} == true ]]; then march=znver2; fi
flags=(-j "$threads" --linker="$linker" --native-opt --march="$march")
if [[ ! -t 0 ]]; then flags+=(--ignore-style); fi
ulimit -Sn 65536 2>/dev/null || true

version=$(clang -dumpversion)
major=${version%%.*}
profdata=llvm-profdata
if command -v "llvm-profdata-$major" >/dev/null; then profdata="llvm-profdata-$major"; fi
cache_dir=${GEM5_PGO_CACHE_DIR:-llvm-pgo}
cache="$cache_dir/spec06-clang$major-$march.profdata"

# Serialize builds in this checkout and pin a private profile for both
# compilation and linking, even if another runner refreshes the shared cache.
exec 9<.
flock 9
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
profile="$work/gem5.profdata"

cache_hit() {
    [[ -s "$cache" ]] || return 1
    if [[ "$mode" == auto ]]; then
        local mtime
        mtime=$(stat -c %Y "$cache") || return 1
        (( $(date +%s) - mtime < 48 * 3600 )) || return 1
    elif [[ "$mode" != use-cache ]]; then
        return 1
    fi
    cp "$cache" "$profile" && "$profdata" show --topn=1 "$profile" >/dev/null
}

# Rename a complete file within the cache filesystem. Concurrent publishers
# need no cross-host lock or separate metadata file.
publish() (
    mkdir -p "$cache_dir" || return 1
    tmp=$(mktemp "$cache.XXXXXXXX") || return 1
    trap 'rm -f -- "$tmp"' EXIT
    cp "$profile" "$tmp" && mv -fT "$tmp" "$cache"
)

if cache_hit; then
    echo "Reusing $cache"
else
    root=/nfs/home/share/checkpoints_profiles/spec06_gcc16_rva23_novec_260820/checkpoint
    checkpoints=(
        "$root/mcf/11326/_11326_0.144730_memory_.zstd"
        "$root/gcc_cpdecl/1944/_1944_0.216865_memory_.zstd"
        "$root/lbm/6382/_6382_0.375486_memory_.zstd"
    )
    for cpt in "${checkpoints[@]}"; do
        [[ -r "$cpt" ]] || { echo "Missing checkpoint: $cpt" >&2; exit 1; }
    done
    GCBV_REF_SO=${GCBV_REF_SO:-$(python3 util/nemu_ref/resolve.py normal)}
    GCBV_REF_SO=$(realpath -e "$GCBV_REF_SO")
    export GCBV_REF_SO

    mkdir -p build_pgo_prof
    trainer="$PWD/build_pgo_prof/build/RISCV/gem5.fast"
    scons "$trainer" "${flags[@]}" --pgo-prof

    # Isolate DRAMSim3 output and merge only this run's profiles.
    pids=()
    raws=()
    for i in "${!checkpoints[@]}"; do
        raws+=("$work/$i/train.profraw")
        echo "Training on ${checkpoints[i]}"
        (
            mkdir "$work/$i"
            cd "$work/$i"
            LLVM_PROFILE_FILE="${raws[i]}" "$trainer" \
                "$GEM5_HOME/configs/example/kmhv3.py" \
                --generic-rv-cpt="${checkpoints[i]}" --maxinsts=3000000
        ) >"$work/$i.log" 2>&1 &
        pids+=("$!")
    done
    failed=0
    cause="a thread reached the max instruction count"
    for i in "${!pids[@]}"; do
        if ! wait "${pids[i]}" || [[ ! -s ${raws[i]} ]] ||
                ! grep -E "^Exiting @ tick [0-9]+ because $cause$" "$work/$i.log"; then
            echo "Training failed on ${checkpoints[i]}" >&2
            cat "$work/$i.log" >&2
            failed=1
        fi
    done
    (( ! failed ))
    "$profdata" merge "${raws[@]}" -o "$profile"
    "$profdata" show --topn=1 "$profile"
    if publish; then
        echo "Published $cache"
        if [[ "$mode" == profile-only ]]; then exit 0; fi
    else
        echo "Failed to publish $cache" >&2
        if [[ "$mode" == profile-only ]]; then exit 1; fi
    fi
fi

scons build/RISCV/gem5.fast "${flags[@]}" --with-lto --pgo-use="$profile"
