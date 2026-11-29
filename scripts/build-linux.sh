#!/usr/bin/env bash
set -euo pipefail

repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
source "$repo_root/scripts/kernel-paths.sh"
if [[ ${GFLUX_PATCH_TRANSACTION:-} != 1 ]]; then
    if python3 "$repo_root/scripts/linux-patches.py" --expect base check >/dev/null 2>&1; then
        exec python3 "$repo_root/scripts/linux-patches.py" --cwd "$repo_root" run -- \
            env GFLUX_PATCH_TRANSACTION=1 "$repo_root/scripts/build-linux.sh" "$@"
    fi
    python3 "$repo_root/scripts/linux-patches.py" --expect applied check
fi
output_dir=${GFLUX_R3_OUTPUT:-"$repo_root/build/$KERNEL_VERSION/libos-monitor"}
config=${GFLUX_R3_CONFIG:-defconfig}
jobs=${GFLUX_BUILD_JOBS:-16}

if [[ ! -f "$GFLUX_LINUX_SOURCE/init/main.c" ]]; then
    echo "linux is missing its Flux Linux baseline; run scripts/import-linux.sh" >&2
    exit 1
fi
# Check maintained upstream restorations and the required Linux patches before
# compiling, even when the caller did not run the separate test target.
(
    cd "$repo_root"
    python3 scripts/check-linux-restorations.py
)
mkdir -p "$output_dir"
output_dir=$(cd "$output_dir" && pwd)
kernel_make=(make -C "$GFLUX_LINUX_SOURCE" O="$output_dir" ARCH=gflux)
if [[ ! -f "$output_dir/.config" ]]; then
    "${kernel_make[@]}" "$config"
fi
"${kernel_make[@]}" olddefconfig
build_inputs_hash=$(python3 - "$output_dir/.config" "$GFLUX_KERNEL_PATCHES/monitor" <<'PY'
import hashlib
from pathlib import Path
import sys

config, directory = Path(sys.argv[1]), Path(sys.argv[2])
series = (directory / "series").read_bytes()
digest = hashlib.sha256()
digest.update(config.read_bytes())
digest.update(b"\0series\0" + series)
for line in series.decode().splitlines():
    name = line.strip()
    if name and not name.startswith("#"):
        digest.update(b"\0patch\0" + name.encode() + b"\0")
        digest.update((directory / name).read_bytes())
print(digest.hexdigest())
PY
)
stamp="$output_dir/.gflux-built-inputs.sha256"
configured_stamp="$output_dir/.gflux-configured-inputs.sha256"
# A changed config or patch series must retire stale objects. A failed compile
# with unchanged inputs can retain Kbuild's completed objects for the next try.
previous_inputs=
if [[ -f $configured_stamp ]]; then
    previous_inputs=$(cat "$configured_stamp")
elif [[ -f $stamp ]]; then
    previous_inputs=$(cat "$stamp")
fi
if [[ $previous_inputs != "$build_inputs_hash" ]]; then
    "${kernel_make[@]}" clean
    "${kernel_make[@]}" olddefconfig
fi
printf '%s\n' "$build_inputs_hash" > "$configured_stamp.tmp"
mv "$configured_stamp.tmp" "$configured_stamp"
"${kernel_make[@]}" -j"$jobs"

# Validate the R0-loaded Linux image and its notification instructions.
test -s "$output_dir/gflux.elf"
send_instructions=$(objdump -d "$output_dir/arch/gflux/kernel/irq.o")
if grep -E '[[:space:]]senduipi([[:space:]]|$)' <<<"$send_instructions" >/dev/null; then
    echo "arch/gflux notification send regressed to hardware SENDUIPI" >&2
    exit 1
fi
irq_instructions=$(objdump -d "$output_dir/kernel/softirq.o")
if grep -E '[[:space:]](testui|stui|clui)([[:space:]]|$)' <<<"$irq_instructions" >/dev/null; then
    echo "Linux IRQ flags regressed to hardware UINTR controls" >&2
    exit 1
fi
gflux_symbols=$(nm --defined-only "$output_dir/gflux.elf")
if ! grep -q '^CONFIG_GFLUX_SELFTEST=y$' "$output_dir/.config" &&
    grep -E '[[:space:]](fault_sync_count|gflux_fault_count)$' <<<"$gflux_symbols" >/dev/null; then
    echo "selftest fault accounting must not be linked into a timing image" >&2
    exit 1
fi
if grep -E '[[:space:]](gflux_ops|platform_ops|gflux_host_fsbases|gflux_host_dev_fd|gflux_hostfs_type|cpu_yield_to_irqs)$' \
    <<<"$gflux_symbols" >/dev/null; then
    echo "linux still links a removed host backend or IRQ-yield hook" >&2
    exit 1
fi
if grep -E '[[:space:]](gflux_signal_handler|gflux_uintr_signal_stack|gflux_take_deferred_fault|uintr_kernel_fault_exit)$' \
    <<<"$gflux_symbols" >/dev/null; then
    echo "linux still contains a removed host signal receiver" >&2
    exit 1
fi
if ! grep -E '[[:space:]]gflux_handle_exception$' <<<"$gflux_symbols" >/dev/null; then
    echo "linux is missing its direct exception entry" >&2
    exit 1
fi
entry_instructions=$(objdump -d "$output_dir/arch/gflux/kernel/entry.o")
if grep -E '[[:space:]]lock[[:space:]]+(bts|btr)' <<<"$entry_instructions" >/dev/null; then
    echo "CPU-owned entry scratch must not use locked inter-CPU bit operations" >&2
    exit 1
fi
if grep -E '[[:space:]](uiret|iret|iretq|iretd)([[:space:]]|$)' <<<"$entry_instructions" >/dev/null; then
    echo "R3 entry must use local JMP or the explicit R0 full-context return, not UIRET/IRET" >&2
    exit 1
fi
for function in gflux_clock_next_event gflux_clock_shutdown gflux_timer_interrupt; do
    timer_instructions=$(objdump -d --disassemble="$function" \
        "$output_dir/arch/gflux/backends/monitor/kernel/timer.o")
    grep -Fq "<$function>:" <<<"$timer_instructions"
    if grep -E '[[:space:]](syscall|int)([[:space:]]|$)' <<<"$timer_instructions" >/dev/null; then
        echo "R3 clockevent arm/cancel/claim must not enter R0" >&2
        exit 1
    fi
done
printf '%s\n' "$build_inputs_hash" > "$stamp.tmp"
mv "$stamp.tmp" "$stamp"
echo "Built linux native ELF: $output_dir/gflux.elf"
