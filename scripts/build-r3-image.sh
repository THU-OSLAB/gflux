#!/usr/bin/env bash
set -euo pipefail

repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
output=${GFLUX_R3_IMAGE_OUTPUT:-"$repo_root/build/r3-image"}
mkdir -p "$output"
output=$(cd "$output" && pwd)

if [[ ! -f "$output/.config" ]]; then
    make -C "$repo_root/gflux-r3" O="$output" ARCH=gflux linux66_compat_defconfig
fi
"$repo_root/gflux-r3/scripts/config" --file "$output/.config" -e GFLUX_EXECUTABLE
make -C "$repo_root/gflux-r3" O="$output" ARCH=gflux olddefconfig
GFLUX_R3_OUTPUT="$output" "$repo_root/scripts/build-r3.sh"
objcopy --strip-debug "$output/vmlinux" "$output/gflux.elf"
cargo run --quiet --manifest-path "$repo_root/Cargo.toml" -p gflux-env -- inspect-r3 "$output/gflux.elf"
echo "Guest ELF: $output/gflux.elf (runtime boot adapter still required)"
