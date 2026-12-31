#!/usr/bin/env bash
# Run on node from a trusted GEM5 checkout. Only --publish writes shared files.
set -euo pipefail
umask 077
cd "$(dirname "$0")"
mode=${1:---prepare}
case "$mode" in
    --check|--prepare|--publish) ;;
    *) echo "Usage: bash util/nemu_ref/sync.sh [--prepare|--check|--publish]" >&2; exit 2 ;;
esac
(( $# <= 1 )) || exit 2
root=/nfs/home/share/gem5_ci/ref/releases
store=${XDG_DATA_HOME:-$HOME/.local/share}/gem5/nemu-ref
release=$(jq -er '.release' lock.json)
names=$(jq -er '.variants | if type == "array" then . else keys_unsorted end | .[]' lock.json)
mapfile -t variants <<< "$names"
for name in "$release" "${variants[@]}"; do
    [[ $name =~ ^[a-zA-Z0-9][a-zA-Z0-9._-]*$ && $name != recipe ]] || exit 2
done
saved=$store/bundles/$release
echo "NEMU $(jq -r .commit lock.json) -> $release (${variants[*]})"

fetch() {
    [[ $3 =~ ^[0-9a-f]{40}$ ]] || exit 2
    git init -q "$1"
    if ! git -C "$1" cat-file -e "$3^{commit}" 2>/dev/null; then
        git -C "$1" fetch -q --depth=1 --no-tags -- "$2" "$3"
    fi
}

# Hash file names and contents, ignoring timestamps and archive metadata.
digest() (
    set -eo pipefail
    [[ -d $1 && ! -L $1 ]] || { echo "Missing or unsafe directory: $1" >&2; exit 1; }
    cd "$1"
    unsafe=$(find . ! -type d ! -type f -print -quit)
    [[ -z $unsafe ]] || { echo "Unexpected file: $1/$unsafe" >&2; exit 1; }
    find . -type f -printf "%P\0" | LC_ALL=C sort -z | xargs -0 sha256sum -- | sha256sum | cut -d" " -f1
)

prepare() {
    local source=$store/NEMU out=$tmp/package/$release v path repo
    declare -A deps=(
        [resource/softfloat/repo]=ucb-bar/berkeley-softfloat-3
        [resource/gcpt_restore]=OpenXiangShan/LibCheckpointAlpha
        [resource/LibCheckpoint]=OpenXiangShan/LibCheckpoint
        [resource/nanopb]=nanopb/nanopb
    )
    [[ $(jq '.dependencies | length' lock.json) == "${#deps[@]}" ]] || {
        echo "Check the dependency repositories in sync.sh" >&2
        exit 1
    }
    fetch "$source" "$(jq -er .repository lock.json)" "$(jq -er .commit lock.json)"
    for path in "${!deps[@]}"; do
        repo="https://github.com/${deps[$path]}.git"
        fetch "$source/$path" "$repo" "$(jq -er --arg p "$path" '.dependencies[$p]' lock.json)"
    done
    mkdir -p "$out/recipe"
    cp -- lock.json *.config build.py resolve.py *.md "$out/recipe/"
    python3 -I "$out/recipe/build.py" --source "$source" --output "$tmp/build" || {
        tail -n 40 "$tmp"/build/*/build.log >&2
        exit 1
    }
    for v in "${variants[@]}"; do
        mkdir "$out/$v"
        cp "$tmp/build/$v"/{manifest.json,riscv64-nemu-interpreter-so{,.config,.autoconf.h}} "$out/$v/"
        python3 -I resolve.py "$v" --root "$tmp/package"
    done
    digest "$out" > "$tmp/package/sha256"
    mv -T -n "$tmp/package" "$saved"
}

if [[ $mode != --check && ! -e $saved ]]; then
    if [[ -e $root/$release || -L $root/$release ]]; then
        echo "Release exists on node. Use --check or restore the original bundle at $saved." >&2
        exit 1
    fi
    mkdir -p "$store/bundles"
    tmp=$(mktemp -d "$store/.build-XXXXXXXX")
    trap 'rm -rf -- "$tmp"' EXIT
    prepare
fi

# A read-only comparison can also check releases predating this tool.
if [[ $mode == --check && ! -e $saved ]]; then
    expected=$(digest "$root/$release")
else
    expected=$(<"$saved/sha256")
    actual=$(digest "$saved/$release")
    [[ $actual == "$expected" ]] || { echo "Damaged bundle: $saved" >&2; exit 1; }
    cmp build.py "$saved/$release/recipe/build.py"
    for v in "${variants[@]}"; do
        python3 -I resolve.py "$v" --root "$saved" >/dev/null
    done
    echo "Private bundle $saved ($expected)"
    if [[ $mode == --prepare ]]; then exit 0; fi
fi
[[ $expected =~ ^[0-9a-f]{64}$ ]] || exit 1

# Use identical checks on both hosts. Never execute files from a shared tree.
receive() {
    set -euo pipefail
    local dest=$1/$2 expected=$3 mode=$4 actual
    if [[ $mode == --publish && ! -e $dest && ! -L $dest ]]; then
        umask 022
        stage=$(mktemp -d "$1/.ref-XXXXXXXX")
        trap 'rm -rf -- "$stage"' EXIT
        mkdir "$stage/data"
        tar --no-same-owner -xzf - -C "$stage/data"
        chmod -R u=rwX,go=rX "$stage/data"
        actual=$(digest "$stage/data")
        [[ $actual == "$expected" ]] || { echo "Damaged transfer" >&2; exit 1; }
        mv -T -n "$stage/data" "$dest"
    elif [[ $mode == --publish ]]; then
        cat >/dev/null
    fi
    echo "$(hostname) checking $dest"
    actual=$(digest "$dest")
    [[ $actual == "$expected" ]] || { echo "Conflicting release: $dest" >&2; exit 1; }
    echo "Verified $dest ($actual)"
}

send_bundle() {
    if [[ $mode == --publish ]]; then tar -C "$saved/$release" -czf - .; fi
}

send_bundle | receive "$root" "$release" "$expected" "$mode"
for v in "${variants[@]}"; do
    so=$(python3 -I resolve.py "$v" --root "$root")
    test -r "$so.autoconf.h"
    echo "$so"
done
# Pass the receiver through the login shell as one quoted argument.
remote="$(declare -f digest receive); receive $root $release $expected $mode"
quoted=$(python3 -I -c 'import shlex, sys; print(shlex.quote(sys.argv[1]))' "$remote")
send_bundle | ssh -o StrictHostKeyChecking=yes open06 "bash -c $quoted"
