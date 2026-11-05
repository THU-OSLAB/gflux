# gFlux components and execution backends

The workspace has five Rust crates and one common LibOS Linux source tree.

| Component | Ownership |
| --- | --- |
| `manager/` (`gflux-manager`) | OCI input, authorized host resources, instance lifecycle and backend process ownership |
| `init/` (`gflux-init`) | Workload launch validation and initialization inside the LibOS, followed by application exec |
| `backends/linux/` (`gflux-backend-linux`) | Linux host CPU workers, memory, signals and kmod/UMM integration |
| `backends/monitor/` (`gflux-backend-monitor`) | Privileged monitor boot, page tables, interrupts and timers |
| `abi/` (`gflux-abi`) | Runtime-independent boot/image and bounded launch contracts |
| `linux/` | Shared Linux scheduler, MM, VFS, syscall and process semantics; one `arch/gflux` port |
| `kmod/` | Kernel-side interface used by the Linux backend |

The manager depends on `gflux-abi`, not on either execution implementation.
Both backends and init also depend on the contracts. The monitor builds without
`std`; launch allocations are an opt-in ABI feature. The manager's `platform/`
module adapts the host OS, while its lifecycle code owns VM/backend processes.

OCI JSON is parsed once by the manager. It emits the versioned launch contract;
init decodes it and applies namespaces, mounts, identity, capabilities, limits
and exec inside the LibOS. A backend consumes its own boot/resource configuration
and boots the common Linux instance. Backend CPU placement is distinct from the
Linux task scheduler.

## Build dimensions

`GFLUX_BACKEND=linux|monitor` selects the execution environment.
`GFLUX_ARCH=x86|riscv` selects its ISA. `GFLUX_MM=kmod|umm` selects a Linux
memory mechanism; it is not a third execution backend. The monitor currently
supports x86, including machines without UINTR. Linux supports x86/kmod,
RV64/kmod and RV64/UMM. UMM requires RV64 MPK and retains the kernel-side adapter
for admission and privileged operations.

The previous `guest`, `kmod` and `umm` backend values remain accepted build
aliases. `FLUX_ARCH` and `FLUX_BACKEND` are also accepted while existing scripts
are migrated. `make backend-info` prints the canonical selection.

`linux/arch/gflux/arch/{x86,riscv}` holds ISA code. Internal backend glue lives
in `linux/arch/gflux/backends/{linux,monitor}`. Both modes use `ARCH=gflux` and
`CONFIG_GFLUX_*`. Native outputs default to `build/<isa>-<mm>`; `BUILD_DIR`
overrides them. Keep independent configurations in independent output trees.

The shared source has two maintained generic-Linux patch profiles:
`patches/linux/series` for the monitor path and `patches/flux-linux/series`
for Linux. Both use the same source lock and transactional restoration. A
competing build fails before changing source. Run builds through the root
Makefile rather than bypassing the transaction.

## Native execution

Cargo builds the Linux backend and the independent init. Native builds link
`libgflux-linux.so` from the common Linux source; register/signal transitions
are the only assembly in the runtime. The host module and Linux kernel keep
their own existing kernel-language implementation.

Manager prepares authorized exports and a launch description. Monitor exposes
those resources through virtio devices; Linux mounts the prepared host resources
before invoking init. Init resolves export identifiers through the selected
transport and applies one shared set of container policies. No backend parses
OCI JSON or contains a second OCI lifecycle implementation.
