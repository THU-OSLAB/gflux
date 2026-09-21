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
Linux tree. r0 validates, loads and enters it on one leased worker with guest
boot metadata, stack, GS and runtime operations; see `docs/linux-image.md`.
Real timer IRQs run Linux initialization and the non-MPK initramfs ELF `/init`.
Native guest mm services, runtime pages and the instruction rewriter pass
application fault/signal/JIT/fork tests; see `docs/guest-rewrite.md`. MPK
application rewriting still returns `-EOPNOTSUPP`.

The legacy `defconfig` was saved with NOMMU and is not the tested port
configuration. In this source version it normalizes to MMU without THP and
fails the shmem `HPAGE_PMD_SIZE` build assertion. The Linux 6.6 compatibility
configuration includes SMP, MMU, THP, and the intended compatibility features.

Successful object compilation does not prove full Linux/application boot.
The remaining inherited dependencies are visible in the actual copied code:

| Path in `arch/gflux` | Inherited mechanism | Required guest mechanism |
| --- | --- | --- |
| `kernel/x86/entry.S` | library mode retains UIRET | executable mode uses task-owned contexts and checked r0 resume, without UIRET; non-MPK application returns are verified |
| `mm/mmu.c`, `mm/guest.c`, `kernel/x86/process.c` | library mode retains host projection | executable mode has r0-owned roots/handles, checked shared-software-PTE commits and CR3 switching; basic application fork/COW passes, Linux SMP remains |
| `kernel/setup.c`, `kernel/x86/percpu.c`, `mm/numa.c` | library mode uses host identity/memory | guest boot metadata, leased memory and GS installation work for one Linux CPU; secondary Linux CPU startup remains |
| `kernel/fault.c`, `kernel/guest_exception.c`, `kernel/x86/signal.c` | Linux MM/exception handling and application signals | direct entry and validated resume pass sleeping kernel faults and a non-MPK application signal/FS/SIMD round trip |
| `kernel/time.c`, `kernel/x86/timer-uintr.c` | runtime timer callbacks | executable mode uses r0 sidecar deadlines/claims and software notifications; timer IRQ acknowledgement is verified |

In particular, directly reusing Flux's current software PTE encoding as an
x86 hardware root would be incorrect. The MM adaptation must be reviewed
against the actual page-table representation before wiring CR3 activation.

The software IRQ-flags implementation defines `gflux_irq_state` as a normal
Linux per-CPU object and accesses it with the r3 GS offset. Its shared-state
helpers are exercised in a real CPL3 C probe under r0, including synchronous
pending delivery on re-enable and nested save/restore. Guest Linux now installs
GS and re-registers its notification state after per-CPU relocation. The
bootstrap test additionally observes an actual Linux timer IRQ acknowledgement;
the direct-fault test additionally covers sleeping fault handoff with another
faulting task, register/FS/SIMD restore, alias repair and IRQ-off fixup.
The non-MPK application regression also checks user faults, signals, JIT
restoration and fork/COW. Linux SMP and MPK isolation remain unverified.

See `docs/direct-exceptions.md` in the project root for the direct exception
contract, removed host-signal machinery and remaining entry/MM integration.

No DPDK, SPDK, hostfs, or general host syscall forwarding belongs in the first
prototype.
