#!/usr/bin/env bash
set -euo pipefail

repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
source "$repo_root/scripts/kernel-paths.sh"
profile=${GFLUX_PROFILE:-release}

for command in rustup cargo grub-file grub-mkrescue xorriso mformat; do
    if ! command -v "$command" >/dev/null 2>&1; then
        echo "missing build dependency: $command (run scripts/setup-host.sh)" >&2
        exit 1
    fi
done
if [[ ! -f /usr/lib/grub/i386-pc/cdboot.img ]]; then
    echo "missing GRUB BIOS modules (install grub-pc-bin or run scripts/setup-host.sh)" >&2
    exit 1
fi

if ! rustup target list --installed | grep -qx x86_64-unknown-none; then
    rustup target add x86_64-unknown-none
fi

profile_flag=()
if [[ "$profile" == release ]]; then
    profile_flag=(--release)
elif [[ "$profile" != debug ]]; then
    echo "unsupported GFLUX_PROFILE=$profile (expected release or debug)" >&2
    exit 2
fi

cd "$repo_root"
feature_flag=()
if [[ -n ${GFLUX_R0_FEATURES:-} ]]; then
    feature_flag=(--features "$GFLUX_R0_FEATURES")
fi
cargo build -p gflux-backend-monitor --target x86_64-unknown-none "${profile_flag[@]}" "${feature_flag[@]}"
kernel="$repo_root/target/x86_64-unknown-none/$profile/gflux-backend-monitor"

if ! grub-file --is-x86-multiboot "$kernel"; then
    echo "invalid Multiboot kernel: $kernel" >&2
    exit 1
fi

iso_root="$repo_root/build/$KERNEL_VERSION/iso-root"
iso_image="$repo_root/build/$KERNEL_VERSION/gflux-monitor.iso"
grub_config="$repo_root/scripts/grub.cfg"
if [[ -n ${GFLUX_R3_ELF:-} ]]; then
    test -f "$GFLUX_R3_ELF"
    iso_root="$repo_root/build/$KERNEL_VERSION/iso-root-r3"
    iso_image="$repo_root/build/$KERNEL_VERSION/gflux-monitor-linux.iso"
    grub_config="$repo_root/scripts/grub-linux.cfg"
fi
mkdir -p "$iso_root/boot/grub"
install -m 0644 "$kernel" "$iso_root/boot/gflux-monitor"
if [[ -n ${GFLUX_R3_MEMORY:-} ]]; then
    if [[ ! "$GFLUX_R3_MEMORY" =~ ^[1-9][0-9]*[GM]$ ]]; then
        echo 'GFLUX_R3_MEMORY must be a positive integer with G or M suffix' >&2
        exit 2
    fi
    [[ -n ${GFLUX_R3_ELF:-} ]] || { echo 'GFLUX_R3_MEMORY requires a Linux image' >&2; exit 2; }
    sed "s|multiboot /boot/gflux-monitor|multiboot /boot/gflux-monitor gflux.r3_mem=$GFLUX_R3_MEMORY|" \
        "$grub_config" > "$iso_root/boot/grub/grub.cfg"
else
    install -m 0644 "$grub_config" "$iso_root/boot/grub/grub.cfg"
fi
if [[ -n ${GFLUX_R3_ELF:-} ]]; then
    install -m 0644 "$GFLUX_R3_ELF" "$iso_root/boot/gflux.elf"
fi
grub-mkrescue -o "$iso_image" "$iso_root" >/dev/null 2>&1

echo "$iso_image"
