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

function run_cmd() {
    if [ "${GEM5_PGO_DRY_RUN:-0}" = "1" ]; then
        printf '[dry-run] %q' "$1"
        shift
        for arg in "$@"; do
            printf ' %q' "$arg"
        done
        printf '\n'
    else
        "$@"
    fi
}

function detect_clang_major() {
    clang --version 2>/dev/null | sed -nE 's/.*version ([0-9]+)\..*/\1/p' | head -n 1
}

function read_meta_field() {
    local meta_file="$1" key="$2"
    if [ -f "$meta_file" ]; then
        awk -F= -v k="$key" '$1 == k { sub(/^[^=]*=/, ""); print; exit }' "$meta_file"
    fi
}

function file_age_seconds() {
    local path="$1" now mtime
    now=$(date +%s)
    mtime=$(stat -c %Y "$path" 2>/dev/null || stat -f %m "$path")
    echo $(( now - mtime ))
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

# Operating mode:
#   auto         (default): reuse cached profdata if < GEM5_PGO_MAX_AGE_HOURS old and compatible; else regenerate
#   use-cache             : reuse cached profdata regardless of age if valid/compatible; regenerate only if missing/invalid
#   refresh               : force regenerate profdata and build final binary
#   profile-only          : force regenerate and publish profdata, skip final binary build
pgo_mode="${GEM5_PGO_MODE:-auto}"
if [ "${GEM5_PGO_REFRESH:-0}" = "1" ] && [ "$pgo_mode" != "profile-only" ]; then
    pgo_mode="refresh"
fi
case "$pgo_mode" in
    auto|use-cache|refresh|profile-only) ;;
    *)
        echo "Invalid GEM5_PGO_MODE='$pgo_mode' (expected: auto, use-cache, refresh, profile-only)" >&2
        exit 1
        ;;
esac

# Maximum cache age in hours for mode=auto (default: 48h = 2 days; 0=always refresh; -1/never=no expiry)
pgo_max_age_hours="${GEM5_PGO_MAX_AGE_HOURS:-48}"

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

# Resolve cached/shared profdata location
if [ -n "${GEM5_PGO_PROFDATA:-}" ]; then
    profdata_file=$(realpath -m "$GEM5_PGO_PROFDATA")
elif [ "${GITHUB_ACTIONS:-}" = "true" ] && [ -d /nfs/home/share/gem5_ci/performance_data ]; then
    repo_scope="${GITHUB_REPOSITORY_ID:-default}"
    profdata_file="/nfs/home/share/gem5_ci/performance_data/pgo-cache/${repo_scope}/gem5_single.profdata"
else
    profdata_file="${pgo_dir}/gem5_single.profdata"
fi
profdata_meta="${profdata_file}.meta"
clang_major=$(detect_clang_major || true)

# Decide whether we can reuse the cached profdata or need to regenerate it.
need_profile=1
cache_reason="forced by mode=${pgo_mode}"

if [ "$pgo_mode" = "auto" ] || [ "$pgo_mode" = "use-cache" ]; then
    if [ ! -s "$profdata_file" ]; then
        cache_reason="cache missing or empty ($profdata_file)"
    else
        meta_clang_major=$(read_meta_field "$profdata_meta" "clang_major" || true)
        if [ -n "$clang_major" ] && [ -n "$meta_clang_major" ] && [ "$meta_clang_major" != "$clang_major" ]; then
            cache_reason="clang major mismatch (cache=${meta_clang_major}, host=${clang_major})"
        elif command -v llvm-profdata >/dev/null 2>&1 && ! llvm-profdata show --topn=1 "$profdata_file" >/dev/null 2>&1; then
            cache_reason="cached profdata unreadable by current llvm-profdata"
        elif [ "$pgo_mode" = "use-cache" ]; then
            age_sec=$(file_age_seconds "$profdata_file")
            need_profile=0
            cache_reason="cache hit (mode=use-cache, age=$(( age_sec / 3600 ))h)"
        else
            if [ "$pgo_max_age_hours" = "never" ] || [ "$pgo_max_age_hours" -lt 0 ] 2>/dev/null; then
                age_sec=$(file_age_seconds "$profdata_file")
                need_profile=0
                cache_reason="cache hit (no expiry, age=$(( age_sec / 3600 ))h)"
            elif [ "$pgo_max_age_hours" -eq 0 ] 2>/dev/null; then
                cache_reason="max_age_hours=0"
            else
                age_sec=$(file_age_seconds "$profdata_file")
                max_age_sec=$(( pgo_max_age_hours * 3600 ))
                if [ "$age_sec" -lt "$max_age_sec" ]; then
                    need_profile=0
                    cache_reason="cache hit (age=$(( age_sec / 3600 ))h < ${pgo_max_age_hours}h)"
                else
                    cache_reason="cache expired (age=$(( age_sec / 3600 ))h >= ${pgo_max_age_hours}h)"
                fi
            fi
        fi
    fi
fi

echo "PGO settings: mode=$pgo_mode linker=$pgo_linker march=$pgo_march lto=${GEM5_PGO_LTO:-1} threads=$build_threads"
echo "PGO cache: file=$profdata_file decision=$([ "$need_profile" -eq 0 ] && echo REUSE || echo GENERATE) ($cache_reason)"

active_profdata="$profdata_file"

if [ "$need_profile" -eq 1 ]; then
    # Check checkpoint used for PGO profiling only when generating a new profile
    export GEM5_PGO_CPT=${GEM5_PGO_CPT:-/nfs/home/share/gem5_ci/checkpoints/coremark-riscv64-xs.bin}
    checkForVariable GEM5_PGO_CPT

    mkdir -p "$pgo_dir" "$prof_root"
    rm -f "$pgo_dir"/*.profraw "$pgo_dir/gem5_single.profdata.tmp."*

    # 1. Build gem5 with PGO instrumentation (without LTO to keep stage-1 build fast)
    run_cmd env CC=clang CXX=clang++ scons "$prof_bin" -j "$build_threads" \
        --linker="$pgo_linker" --native-opt --march="$pgo_march" \
        --pgo-prof --pgo-dir="$pgo_dir" "${scons_extra[@]}"
    check $?

    # 2. Run instrumented gem5 on the training workload
    pushd "$pgo_dir" >/dev/null
    export LLVM_PROFILE_FILE="$pgo_dir/default.profraw"

    run_cmd "$prof_bin" \
        "$pgo_config" \
        --raw-cpt \
        --generic-rv-cpt="$GEM5_PGO_CPT"
    check $?

    # 3. Merge collected profile data into a local temp file, then move atomically
    local_profdata="${pgo_dir}/gem5_single.profdata"
    local_tmp="${local_profdata}.tmp.$$"
    if [ "${GEM5_PGO_DRY_RUN:-0}" = "1" ]; then
        run_cmd llvm-profdata merge "$pgo_dir"/*.profraw --output="$local_tmp"
    else
        llvm-profdata merge "$pgo_dir"/*.profraw --output="$local_tmp"
        check $?
        mv -f "$local_tmp" "$local_profdata"
    fi
    popd >/dev/null

    # Write metadata sidecar
    git_sha=$(git -C "$gem5_home" rev-parse HEAD 2>/dev/null || echo "unknown")
    clang_ver=$(clang --version 2>/dev/null | head -n 1 || echo "unknown")
    local_meta="${local_profdata}.meta"
    if [ "${GEM5_PGO_DRY_RUN:-0}" != "1" ]; then
        cat > "${local_meta}.tmp.$$" <<EOF
generated_at=$(date -u +%Y-%m-%dT%H:%M:%SZ)
generated_epoch=$(date +%s)
git_sha=${git_sha}
clang_major=${clang_major:-unknown}
clang_version=${clang_ver}
march=${pgo_march}
config=${pgo_config}
checkpoint=${GEM5_PGO_CPT}
EOF
        mv -f "${local_meta}.tmp.$$" "$local_meta"
    fi

    active_profdata="$local_profdata"

    # Atomically publish to the configured cache location if distinct from local_profdata
    if [ "$profdata_file" != "$local_profdata" ]; then
        if [ "${GEM5_PGO_DRY_RUN:-0}" = "1" ]; then
            echo "[dry-run] publish $local_profdata -> $profdata_file (atomic rename)"
            active_profdata="$profdata_file"
        else
            pub_dir=$(dirname "$profdata_file")
            if mkdir -p "$pub_dir" 2>/dev/null && \
               cp "$local_profdata" "${profdata_file}.tmp.$$" 2>/dev/null && \
               mv -f "${profdata_file}.tmp.$$" "$profdata_file" 2>/dev/null; then
                cp "$local_meta" "${profdata_meta}.tmp.$$" 2>/dev/null && \
                    mv -f "${profdata_meta}.tmp.$$" "$profdata_meta" 2>/dev/null || true
                active_profdata="$profdata_file"
                echo "Published PGO profdata to $profdata_file"
            else
                rm -f "${profdata_file}.tmp.$$" "${profdata_meta}.tmp.$$" 2>/dev/null || true
                if [ "$pgo_mode" = "profile-only" ]; then
                    echo "ERROR: Failed to publish PGO profdata to $profdata_file" >&2
                    exit 1
                fi
                echo "WARNING: Cache path $profdata_file is not writable; using local $local_profdata" >&2
            fi
        fi
    fi

    if [ "$pgo_mode" = "profile-only" ]; then
        printf "PGO profile generation is done! Profile: %s\n" "$active_profdata"
        exit 0
    fi
fi

# Ensure parent directory exists for out-of-tree targets (SConstruct uses os.mkdir)
if [ "${GEM5_PGO_DRY_RUN:-0}" != "1" ] && [[ "$final_bin" == */build/* ]]; then
    mkdir -p "${final_bin%/build/*}"
fi

# 4. Build final PGO + ThinLTO + native-opt gem5.fast
run_cmd env CC=clang CXX=clang++ scons "$final_bin" -j "$build_threads" \
    --linker="$pgo_linker" "${pgo_lto_flag[@]}" \
    --native-opt --march="$pgo_march" \
    --pgo-use="$active_profdata" "${scons_extra[@]}"
check $?

printf "PGO build is done! Output: %s (profile: %s)\n" "$final_bin" "$active_profdata"
