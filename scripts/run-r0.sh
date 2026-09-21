#!/usr/bin/env bash
set -euo pipefail

repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
profile=${GFLUX_PROFILE:-release}
image=${GFLUX_IMAGE:-"$repo_root/build/gflux-r0.iso"}
accel=${GFLUX_ACCEL:-kvm}
cpus=${GFLUX_CPUS:-1}
memory=${GFLUX_MEMORY:-256M}

if [[ ! -f "$image" ]]; then
    "$repo_root/scripts/build-r0.sh" >/dev/null
fi

case "$accel" in
    kvm) cpu=host ;;
    tcg) cpu=max ;;
    *) echo "unsupported GFLUX_ACCEL=$accel (expected kvm or tcg)" >&2; exit 2 ;;
esac

qemu=(
    qemu-system-x86_64
    -machine "q35,accel=$accel"
    -cpu "$cpu"
    -smp "$cpus"
    -m "$memory"
    -display none
    -serial stdio
    -monitor none
    -no-reboot
    -no-shutdown
    -cdrom "$image"
)

if [[ ${GFLUX_QEMU_SUDO:-0} == 1 ]]; then
    exec sudo --preserve-env=PATH "${qemu[@]}"
else
    exec "${qemu[@]}"
fi
