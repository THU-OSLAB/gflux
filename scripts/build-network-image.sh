#!/usr/bin/env bash
# Build the freestanding TCP smoke with mlx5 directpath and Flux FastNet enabled.
set -euo pipefail
repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$repo_root"
rootfs="$repo_root/build/network-rootfs"
mkdir -p "$rootfs"/{dev,proc,sys} build/r3-image
"${CC:-cc}" -c -O2 -ffreestanding -fno-builtin -fno-stack-protector -fno-pie \
    -Wall -Wextra -Werror -Ilinux/arch/gflux/include/uapi \
    -DGFLUX_TEST_NETWORK_IPV4="${GFLUX_TEST_NETWORK_IPV4:-0xc0a83c47U}" \
    tests/apps/native-network.c -o build/native-network.o
"${CC:-cc}" -c tests/apps/native-network.S -o build/native-network-start.o
"${LD:-ld}" -static -z noexecstack -o "$rootfs/init" \
    build/native-network-start.o build/native-network.o
if [[ ! -f build/r3-image/.config ]]; then
    make -C linux O="$repo_root/build/r3-image" ARCH=gflux defconfig
fi
linux/scripts/config --file build/r3-image/.config \
    -e MLX5_CORE -e MLX5_CORE_EN -e NET_DEV_FNET -e DEVTMPFS -e BLK_DEV_INITRD
GFLUX_INITRAMFS_SOURCE="$rootfs" scripts/build-libos-image.sh
GFLUX_R3_ELF="$repo_root/build/r3-image/gflux.elf" GFLUX_R3_MEMORY=1G scripts/build-monitor.sh
cargo build --release -p gflux-manager
