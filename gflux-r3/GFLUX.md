# gflux-r3 integration notes

This directory contains the complete Flux Linux tree imported from ar200ca.
`GFLUX_BASELINE.md` records its source commit and tree IDs.
`scripts/import-r3.sh` copies the complete kernel and then copies Flux's
`arch/flux` to `arch/gflux`, preserving the gFlux ABI and entry files.

The port keeps Flux's Linux subsystems, entry paths, scheduler, signals, fork,
and process semantics. Changes under `arch/gflux` replace host-device ioctls,
hardware UINTR send/return, signal-mediated page faults, and host `mm_struct`
ownership with the explicit gflux-r0 ABI as those parts of the port land.

Run `make build-r3` to build the Linux relocatable object at
`build/r3/gflux.o`, using `ARCH=gflux` and Flux's `linux66_compat_defconfig`.
The build uses `arch/gflux` for Kconfig, implementation objects, generated
syscall tables, vDSO, and exported headers. Only `arch/gflux` is retained for
this port; the original `arch/flux` is available in the source repository and
the import commit's history. `host-abi/include` supplies the public ABI headers
that the source Flux kernel formerly obtained from its parent checkout.

The port uses the `gflux_*` / `GFLUX_*` namespace throughout its architecture,
public headers, exported symbols and Linux subsystem hooks. Its configuration
symbols are `CONFIG_GFLUX` and `CONFIG_GFLUX_*`, with no legacy configuration
aliases. `normalize-r3-namespace.sh` applies the same rename to future imports.
When moving a pre-rename build directory forward, regenerate its configuration
from `linux66_compat_defconfig` (or migrate custom configuration symbols) before
building; Kconfig cannot infer renamed option values.

`make build-r3-image` additionally links a fixed-address ELF from this same
Linux tree. r0 can validate and load it from a GRUB module; see the project's
`docs/linux-image.md`. Runtime boot arguments and the handoff are still pending.

The legacy `defconfig` was saved with NOMMU and is not the tested port
configuration. In this source version it normalizes to MMU without THP and
fails the shmem `HPAGE_PMD_SIZE` build assertion. The Linux 6.6 compatibility
configuration includes SMP, MMU, THP, and the intended compatibility features.

Successful object compilation does not mean the guest can boot Linux yet.
The remaining inherited dependencies are visible in the actual copied code:

| Path in `arch/gflux` | Inherited mechanism | Required guest mechanism |
| --- | --- | --- |
| `kernel/x86/entry.S` | notification UIRET return/continuation machinery | r0 entry/return ABI; host signal trampolines and the host rt_sigreturn branch are removed |
| `mm/mmu.c`, `include/asm/mmu_context.h` | software PTE projection through `gflux_host_dev_*`; empty `switch_mm` | r0-owned roots/handles, validated shared page tables, CR3 switching and shootdown acknowledgements |
| `kernel/setup.c`, `kernel/x86/percpu.c`, `mm/numa.c` | host thread identity and host-allocated execution memory | boot metadata, dense pinned vCPU identity and r3 GS installation |
| `kernel/fault.c`, `kernel/x86/signal.c` | direct Linux MM/exception handling and application signal semantics | connect the exported direct-exception entry to the r0 loader and validated register-return ABI; the old host signal receiver is removed |
| `kernel/time.c`, `kernel/x86/timer-uintr.c` | host timer callbacks and UINTR delivery | pinned sidecar timer requests and software notifications |

In particular, directly reusing Flux's current software PTE encoding as an
x86 hardware root would be incorrect. The MM adaptation must be reviewed
against the actual page-table representation before wiring CR3 activation.

The software IRQ-flags implementation defines `gflux_irq_state` as a normal
Linux per-CPU object and accesses it with the r3 GS offset. Its shared-state
helpers are exercised in a real CPL3 C probe under r0, including synchronous
pending delivery on re-enable and nested save/restore. Linux boot must still
install GS and register those per-CPU objects with r0; the C probe exercises
the helpers, not a booted Linux scheduler.

See `docs/direct-exceptions.md` in the project root for the direct exception
contract, removed host-signal machinery and remaining entry/MM integration.

No DPDK, SPDK, hostfs, or general host syscall forwarding belongs in the first
prototype.
