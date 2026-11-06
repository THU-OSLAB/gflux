#!/usr/bin/env bash
# Package two independently backed R3 images into one R0 guest.
set -euo pipefail
repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
source "$repo_root/scripts/kernel-paths.sh"
cd "$repo_root"
lc=${GFLUX_INSTANCE_LC_ELF:-$repo_root/build/$KERNEL_VERSION/libos-image/gflux.elf}
be=${GFLUX_INSTANCE_BE_ELF:-$lc}
memory=${GFLUX_INSTANCE_MEMORY:-512M}
case ${GFLUX_INSTANCE_MODE:-fixed} in
    fixed) elastic= ;;
    local) elastic='gflux.elastic=local' ;;
    *) echo 'invalid instance mode (fixed or local)' >&2; exit 2 ;;
esac
# Guest CPU IDs, independently pinned to host CPUs by the VM runner.
# Fixed boot deliberately leaves unspecified CPUs idle; no automatic split.
lc_cpus=${GFLUX_INSTANCE_LC_CPUS:-1}
be_cpus=${GFLUX_INSTANCE_BE_CPUS:-2}
for cpus in "$lc_cpus" "$be_cpus"; do
    [[ $cpus =~ ^[0-9]+(-[0-9]+)?(,[0-9]+(-[0-9]+)?)*$ ]] || {
        echo 'invalid instance guest CPU list' >&2; exit 2;
    }
done
[[ $memory =~ ^[1-9][0-9]*[GM]$ ]] || { echo 'invalid instance memory size' >&2; exit 2; }
test -s "$lc"
test -s "$be"
feature_flag=()
if [[ -n ${GFLUX_R0_FEATURES:-} ]]; then
    feature_flag=(--features "$GFLUX_R0_FEATURES")
fi
cargo build --release -p gflux-backend-monitor --target x86_64-unknown-none "${feature_flag[@]}"
kernel="$repo_root/target/x86_64-unknown-none/release/gflux-backend-monitor"
grub-file --is-x86-multiboot "$kernel"
out="$repo_root/build/$KERNEL_VERSION/iso-root-instance"
mkdir -p "$out/boot/grub"
install -m 0644 "$kernel" "$out/boot/gflux-monitor"
install -m 0644 "$lc" "$out/boot/lc.elf"
install -m 0644 "$be" "$out/boot/be.elf"
cat >"$out/boot/grub/grub.cfg" <<EOF
set timeout=0
set default=0
serial --unit=0 --speed=115200 --word=8 --parity=no --stop=1
terminal_input serial
terminal_output serial
menuentry "gFlux instances" {
    multiboot /boot/gflux-monitor gflux.r3_mem=$memory
    module /boot/lc.elf gflux.cpus=$lc_cpus $elastic gflux.pci=${GFLUX_INSTANCE_LC_PCI:-}
    module /boot/be.elf gflux.cpus=$be_cpus $elastic gflux.pci=${GFLUX_INSTANCE_BE_PCI:-}
    boot
}
EOF
grub-mkrescue -o "$repo_root/build/$KERNEL_VERSION/gflux-instance.iso" "$out" >/dev/null 2>&1
echo "$repo_root/build/$KERNEL_VERSION/gflux-instance.iso"
