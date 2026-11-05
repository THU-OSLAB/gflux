#!/usr/bin/env bash
set -euo pipefail

repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
output=${GFLUX_R3_IMAGE_OUTPUT:-"$repo_root/build/r3-image"}
mkdir -p "$output"
output=$(cd "$output" && pwd)

# R3 boots on R0 with no host launcher. Embed either
# the caller's initramfs source or a small real ELF for end-to-end bring-up.
initramfs=${GFLUX_INITRAMFS_SOURCE:-"$output/guest-rootfs"}
if [[ -z ${GFLUX_INITRAMFS_SOURCE:-} ]]; then
    mkdir -p "$initramfs"
    "${CC:-cc}" -c -nostdlib "$repo_root/tests/apps/linux-init.S" -o "$output/linux-init.o"
    "${CC:-cc}" -c -O2 -ffreestanding -fno-builtin -fno-stack-protector -fno-pie -Wall -Wextra -Werror \
        "$repo_root/tests/apps/linux-init.c" -o "$output/linux-init-test.o"
    "${LD:-ld}" -static -z noexecstack \
        -o "$initramfs/init" "$output/linux-init.o" "$output/linux-init-test.o"
fi

if [[ ! -f "$output/.config" ]]; then
    make -C "$repo_root/linux" O="$output" ARCH=gflux defconfig
fi
# Linux's standard /dev/console bootstrap needs its device node in the cpio.
# Reuse the upstream file list; never create host device nodes or alter the
# supplied directory. Explicit cpio/file-list inputs keep their own contents.
initramfs_source="$initramfs"
if [[ -d "$initramfs" && ! -e "$initramfs/dev/console" && ! -L "$initramfs/dev/console" ]]; then
    initramfs_source="$repo_root/linux/usr/default_cpio_list $initramfs"
fi
"$repo_root/linux/scripts/config" --file "$output/.config" \
    -e BLK_DEV_INITRD --set-str INITRAMFS_SOURCE "$initramfs_source"
make -C "$repo_root/linux" O="$output" ARCH=gflux olddefconfig
GFLUX_R3_OUTPUT="$output" "$repo_root/scripts/build-linux.sh"
cargo run --quiet --manifest-path "$repo_root/Cargo.toml" -p gflux-manager -- inspect-linux "$output/gflux.elf"
echo "Guest ELF: $output/gflux.elf (run the application regression smoke to verify execution)"
