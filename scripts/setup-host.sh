#!/usr/bin/env bash
set -euo pipefail

if ! command -v apt-get >/dev/null 2>&1; then
    echo "setup-host.sh currently supports Debian/Ubuntu; install QEMU, GRUB BIOS modules, xorriso, and mtools manually" >&2
    exit 1
fi

sudo apt-get update
sudo apt-get install -y \
    qemu-system-x86 \
    grub-common \
    grub-pc-bin \
    grub-efi-amd64-bin \
    xorriso \
    mtools

echo "Host packages are ready. Run 'make doctor' to inspect KVM access and CPU features."
