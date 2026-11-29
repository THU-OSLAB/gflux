#!/usr/bin/env bash
set -euo pipefail

repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
source "$repo_root/scripts/kernel-paths.sh"
host=${GFLUX_HOST:-uos}
output=${GFLUX_GUEST_IMAGE_OUTPUT:-"$repo_root/build/$host/guest-image"}
mkdir -p "$output"
output=$(cd "$output" && pwd)

# The guest boots on the host with no launcher. Embed either the caller's initramfs
# source or a small real ELF for end-to-end bring-up.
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
    make -C "$GFLUX_LINUX_SOURCE" O="$output" ARCH=gflux defconfig
fi
# Linux's standard /dev/console bootstrap needs its device node in the cpio.
# Reuse the upstream file list; never create host device nodes or alter the
# supplied directory. Explicit cpio/file-list inputs keep their own contents.
initramfs_source="$initramfs"
if [[ -d "$initramfs" && ! -e "$initramfs/dev/console" && ! -L "$initramfs/dev/console" ]]; then
    initramfs_source="$GFLUX_LINUX_SOURCE/usr/default_cpio_list $initramfs"
fi
"$GFLUX_LINUX_SOURCE/scripts/config" --file "$output/.config" \
    -e BLK_DEV_INITRD --set-str INITRAMFS_SOURCE "$initramfs_source"
make -C "$GFLUX_LINUX_SOURCE" O="$output" ARCH=gflux olddefconfig
GFLUX_GUEST_OUTPUT="$output" "$repo_root/scripts/build-linux.sh"
cargo run --quiet --manifest-path "$repo_root/Cargo.toml" -p gflux-manager -- inspect-linux "$output/gflux.elf"
echo "guest ELF: $output/gflux.elf (run the application regression smoke to verify execution)"
