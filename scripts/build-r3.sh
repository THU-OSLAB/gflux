#!/usr/bin/env bash
set -euo pipefail

repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
if [[ ${GFLUX_PATCH_TRANSACTION:-} != 1 ]]; then
    if python3 "$repo_root/scripts/linux-patches.py" --expect base check >/dev/null 2>&1; then
        exec python3 "$repo_root/scripts/linux-patches.py" --cwd "$repo_root" run -- \
            env GFLUX_PATCH_TRANSACTION=1 "$repo_root/scripts/build-r3.sh" "$@"
    fi
    python3 "$repo_root/scripts/linux-patches.py" --expect applied check
fi
output_dir=${GFLUX_R3_OUTPUT:-"$repo_root/build/r3"}
config=${GFLUX_R3_CONFIG:-defconfig}
jobs=${GFLUX_BUILD_JOBS:-16}

if [[ ! -f "$repo_root/gflux-r3/init/main.c" ]]; then
    echo "gflux-r3 is missing its Flux Linux baseline; run scripts/import-r3.sh" >&2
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
kernel_make=(make -C "$repo_root/gflux-r3" O="$output_dir" ARCH=gflux)
if [[ ! -f "$output_dir/.config" ]]; then
    "${kernel_make[@]}" "$config"
fi
"${kernel_make[@]}" olddefconfig
build_inputs_hash=$(python3 - "$output_dir/.config" "$repo_root/patches/linux" <<'PY'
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
# Kbuild has retained stale objects after Kconfig expansion. Removing a patch
# from the series also leaves its formerly patched source older than the old
# object. Rebuild every object when either the effective config or patch series
# changes, including the first use of this stamp in an existing output tree.
if [[ ! -f $stamp || $(cat "$stamp") != "$build_inputs_hash" ]]; then
    "${kernel_make[@]}" clean
    "${kernel_make[@]}" olddefconfig
fi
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
    echo "gflux-r3 still links a removed host backend or IRQ-yield hook" >&2
    exit 1
fi
if grep -E '[[:space:]](gflux_signal_handler|gflux_uintr_signal_stack|gflux_take_deferred_fault|uintr_kernel_fault_exit)$' \
    <<<"$gflux_symbols" >/dev/null; then
    echo "gflux-r3 still contains a removed host signal receiver" >&2
    exit 1
fi
if ! grep -E '[[:space:]]gflux_handle_exception$' <<<"$gflux_symbols" >/dev/null; then
    echo "gflux-r3 is missing its direct exception entry" >&2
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
        "$output_dir/arch/gflux/kernel/timer.o")
    grep -Fq "<$function>:" <<<"$timer_instructions"
    if grep -E '[[:space:]](syscall|int)([[:space:]]|$)' <<<"$timer_instructions" >/dev/null; then
        echo "R3 clockevent arm/cancel/claim must not enter R0" >&2
        exit 1
    fi
done
printf '%s\n' "$build_inputs_hash" > "$stamp.tmp"
mv "$stamp.tmp" "$stamp"
echo "Built gflux-r3 native ELF: $output_dir/gflux.elf"
