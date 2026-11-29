#!/usr/bin/env bash
set -euo pipefail

repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
source "$repo_root/scripts/kernel-paths.sh"
# host.mk is the single definition of the default host implementation.
host=${GFLUX_HOST:-$(sed -n 's/^GFLUX_HOST ?= //p' "$repo_root/scripts/host.mk")}
output=${GFLUX_GUEST_IMAGE_OUTPUT:-"$repo_root/build/$host/guest-image"}
mkdir -p "$output"
output=$(cd "$output" && pwd)

# Bootable images pass GFLUX_INITRAMFS_SOURCE (a directory or a cpio file
# list). Without one the kernel ELF is built with BLK_DEV_INITRD disabled.
if [[ ! -f "$output/.config" ]]; then
    make -C "$GFLUX_LINUX_SOURCE" O="$output" ARCH=gflux "GFLUX_HOST=$host" defconfig
fi
if [[ -n ${GFLUX_INITRAMFS_SOURCE:-} ]]; then
    # Linux's standard /dev/console bootstrap needs its device node in the
    # cpio. Reuse the upstream file list; never create host device nodes or
    # alter the supplied directory. Explicit cpio/file-list inputs keep their
    # own contents.
    initramfs_source=$GFLUX_INITRAMFS_SOURCE
    if [[ -d $GFLUX_INITRAMFS_SOURCE && ! -e $GFLUX_INITRAMFS_SOURCE/dev/console &&
          ! -L $GFLUX_INITRAMFS_SOURCE/dev/console ]]; then
        initramfs_source="$GFLUX_LINUX_SOURCE/usr/default_cpio_list $GFLUX_INITRAMFS_SOURCE"
    fi
    "$GFLUX_LINUX_SOURCE/scripts/config" --file "$output/.config" \
        -e BLK_DEV_INITRD --set-str INITRAMFS_SOURCE "$initramfs_source"
else
    "$GFLUX_LINUX_SOURCE/scripts/config" --file "$output/.config" -d BLK_DEV_INITRD
fi
make -C "$GFLUX_LINUX_SOURCE" O="$output" ARCH=gflux "GFLUX_HOST=$host" olddefconfig
GFLUX_HOST="$host" GFLUX_GUEST_OUTPUT="$output" "$repo_root/scripts/build-linux.sh"
cargo run --quiet --manifest-path "$repo_root/Cargo.toml" -p gflux-manager -- inspect-linux "$output/gflux.elf"
echo "guest ELF: $output/gflux.elf"
