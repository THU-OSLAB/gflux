#!/usr/bin/env bash
set -euo pipefail

repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
source_tree=${1:-/mnt/u/tiankaifu/flux-sosp26-ae/flux/kernel}
destination="$repo_root/gflux-r3"

if [[ ! -f "$source_tree/Makefile" || ! -d "$source_tree/arch/flux" ]]; then
    echo "not a Flux Linux source tree: $source_tree" >&2
    exit 2
fi
if [[ -e "$destination/init/main.c" ]]; then
    echo "gflux-r3 already contains a Linux source tree; refusing to overwrite it" >&2
    exit 1
fi

rsync -a --exclude=.git --exclude='*.o' --exclude='*.cmd' \
    --exclude='*.ko' --exclude='*.mod' --exclude='Module.symvers' \
    "$source_tree/" "$destination/"

mkdir -p "$destination/arch/gflux"
echo "Imported read-only reference $source_tree into $destination"

