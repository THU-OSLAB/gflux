#!/usr/bin/env bash
# One ELF module per Seed; manifest records admit any number of R3 instances.
set -euo pipefail
repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$repo_root"
if (( $# < 2 )); then
    echo "usage: $0 manifest seed.elf [seed.elf ...]" >&2
    exit 2
fi
manifest=$1
shift
test -s "$manifest"
for seed in "$@"; do test -s "$seed"; done
memory=${GFLUX_INSTANCE_MEMORY:-512M}
[[ $memory =~ ^[1-9][0-9]*[GM]$ ]] || { echo 'invalid instance memory size' >&2; exit 2; }
feature_flag=()
if [[ -n ${GFLUX_R0_FEATURES:-} ]]; then
    feature_flag=(--features "$GFLUX_R0_FEATURES")
fi
cargo build --release -p gflux-backend-monitor --target x86_64-unknown-none "${feature_flag[@]}"
kernel="$repo_root/target/x86_64-unknown-none/release/gflux-backend-monitor"
grub-file --is-x86-multiboot "$kernel"
out="$repo_root/build/iso-root-multi"
mkdir -p "$out/boot/grub"
# Remove only generated seed modules, including those from a larger previous run.
rm -f "$out"/boot/seed-*.elf
install -m 0644 "$kernel" "$out/boot/gflux-monitor"
install -m 0644 "$manifest" "$out/boot/instances.txt"
config="$out/boot/grub/grub.cfg"
cat >"$config" <<GRUB
set timeout=0
set default=0
serial --unit=0 --speed=115200 --word=8 --parity=no --stop=1
terminal_input serial
terminal_output serial
menuentry "gFlux instances" {
    multiboot /boot/gflux-monitor gflux.r3_mem=$memory
GRUB
index=0
for seed in "$@"; do
    install -m 0644 "$seed" "$out/boot/seed-$index.elf"
    printf '    module /boot/seed-%s.elf\n' "$index" >>"$config"
    index=$((index + 1))
done
cat >>"$config" <<'GRUB'
    module /boot/instances.txt
    boot
}
GRUB
grub-mkrescue -o "$repo_root/build/gflux-multi.iso" "$out" >/dev/null 2>&1
echo "$repo_root/build/gflux-multi.iso"
