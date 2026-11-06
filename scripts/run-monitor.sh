#!/usr/bin/env bash
set -euo pipefail

repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
source "$repo_root/scripts/kernel-paths.sh"
profile=${GFLUX_PROFILE:-release}
image=${GFLUX_IMAGE:-"$repo_root/build/$KERNEL_VERSION/gflux-monitor.iso"}
accel=${GFLUX_ACCEL:-kvm}
cpus=${GFLUX_CPUS:-1}
memory=${GFLUX_MEMORY:-256M}
host_cpus=${GFLUX_HOST_CPUS:-}
guest_name=${GFLUX_GUEST_NAME:-gflux}

if [[ ! -f "$image" ]]; then
    "$repo_root/scripts/build-monitor.sh" >/dev/null
fi

if [[ -n "$host_cpus" ]]; then
    env_bin="$repo_root/target/release/gflux-manager"
    if [[ ! -x "$env_bin" ]]; then
        (cd "$repo_root" && cargo build --release -p gflux-manager)
    fi
    runner=(
        "$env_bin" run-monitor
        --name "$guest_name"
        --image "$image"
        --cpus "$cpus"
        --memory "$memory"
        --accel "$accel"
        --host-cpus "$host_cpus"
    )
    if [[ ${GFLUX_QEMU_SUDO:-0} == 1 ]]; then
        exec sudo --preserve-env=PATH,TMPDIR "${runner[@]}"
    else
        exec "${runner[@]}"
    fi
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
    -chardev stdio,id=gflux-stdio,signal=off
    -serial chardev:gflux-stdio
    -monitor none
    -no-reboot
    -no-shutdown
    -cdrom "$image"
)

if [[ ${GFLUX_QEMU_SUDO:-0} == 1 ]]; then
    exec sudo --preserve-env=PATH,TMPDIR "${qemu[@]}"
else
    exec "${qemu[@]}"
fi
