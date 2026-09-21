#!/usr/bin/env bash
set -euo pipefail

repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
source_repo=${1:-"$HOME/flux-sosp26-ae/flux"}
destination="$repo_root/gflux-r3"

if [[ -f "$source_repo/kernel/Makefile" && -d "$source_repo/kernel/arch/flux" ]]; then
    source_tree="$source_repo/kernel"
elif [[ -f "$source_repo/Makefile" && -d "$source_repo/arch/flux" ]]; then
    source_tree="$source_repo"
    source_repo=$(cd "$source_tree/.." && pwd)
else
    echo "not the Flux repository or its Linux tree: $source_repo" >&2
    exit 2
fi
if [[ -e "$destination/init/main.c" ]]; then
    echo "gflux-r3 already contains a Linux source tree; refusing to overwrite it" >&2
    exit 1
fi

# Preserve the gFlux-specific ABI and entry work while arch/flux is copied as
# the complete architectural baseline. No file in the Flux source is modified.
overlay=$(mktemp -d /tmp/gflux-arch-overlay.XXXXXX)
trap 'rm -rf "$overlay"' EXIT
rsync -a "$destination/arch/gflux/" "$overlay/"

rsync -a --exclude=.git --exclude=/arch/flux/ --exclude='*.o' --exclude='*.cmd' \
    --exclude='*.ko' --exclude='*.mod' --exclude='Module.symvers' \
    "$source_tree/" "$destination/"

mkdir -p "$destination/arch/gflux"
rsync -a "$source_tree/arch/flux/" "$destination/arch/gflux/"

# Flux's kernel includes its public kmod/runtime ABI from outside the Linux
# tree. Keep a provenance-preserving copy inside r3 for the transition; the
# arch/gflux build must not depend on an adjacent original Flux checkout.
if [[ -d "$source_repo/include/flux" ]]; then
    mkdir -p "$destination/host-abi/include"
    rsync -a "$source_repo/include/" "$destination/host-abi/include/"
fi

"$repo_root/scripts/normalize-r3-namespace.sh" "$destination"
rsync -a "$overlay/" "$destination/arch/gflux/"

source_commit=unknown
if git -C "$source_repo" rev-parse --verify HEAD >/dev/null 2>&1; then
    source_commit=$(git -C "$source_repo" rev-parse --verify HEAD)
fi
echo "Imported Flux $source_commit from $source_repo"
echo "Imported arch/flux only as arch/gflux and restored the gFlux overlay"
