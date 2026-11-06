#!/usr/bin/env bash
set -euo pipefail

repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
source "$repo_root/scripts/kernel-paths.sh"
prefix=${GFLUX_GLIBC_PREFIX:-"$repo_root/build/glibc-install"}
rootfs=${GFLUX_OCI_INITRAMFS:-"$repo_root/build/$KERNEL_VERSION/oci-initramfs"}
output=${GFLUX_R3_IMAGE_OUTPUT:-"$repo_root/build/$KERNEL_VERSION/oci-image"}

if [[ ! -s "$prefix/lib/ld-linux-x86-64.so.2" || ! -s "$prefix/lib/libc.so.6" ]]; then
    echo "Build the fixed Flux glibc first: make build-glibc" >&2
    exit 1
fi
mkdir -p "$output"
output=$(cd "$output" && pwd)
if [[ ! -f "$output/.config" ]]; then
    make -C "$GFLUX_LINUX_SOURCE" O="$output" ARCH=gflux defconfig
fi
# OCI uses modern PCI virtqueues and MSI-X. A plain architecture defconfig
# must work too, not only a previously hand-configured regression output.
"$GFLUX_LINUX_SOURCE/scripts/config" --file "$output/.config" \
    -e GFLUX_MPK -e PCI -e PCI_MSI -e VIRTIO_MENU -e VIRTIO_PCI \
    -d VIRTIO_PCI_LEGACY -e FUSE_FS -e VIRTIO_FS -e VIRTIO_CONSOLE \
    -e TTY -e GFLUX_CONSOLE_TTY -d VGA_CONSOLE
GFLUX_INIT_OUTPUT="$rootfs" "$repo_root/scripts/build-init.sh"
mkdir -p "$rootfs/gflux-runtime"
for library in "$prefix"/lib/*.so.*; do
    install -m 0755 "$library" "$rootfs/gflux-runtime/$(basename "$library")"
done
GFLUX_R3_IMAGE_OUTPUT="$output" GFLUX_INITRAMFS_SOURCE="$rootfs" \
    "$repo_root/scripts/build-libos-image.sh"
GFLUX_R3_ELF="$output/gflux.elf" "$repo_root/scripts/build-monitor.sh"
# The launcher and image share a versioned launch-description format.
cargo build --release --manifest-path "$repo_root/Cargo.toml" -p gflux-manager
install -m 0644 "$repo_root/build/$KERNEL_VERSION/gflux-monitor-linux.iso" "$repo_root/build/$KERNEL_VERSION/gflux-oci.iso"
echo "OCI bootstrap image: $repo_root/build/$KERNEL_VERSION/gflux-oci.iso"
