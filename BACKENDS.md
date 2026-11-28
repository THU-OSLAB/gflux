# gFlux components and execution backends

The workspace has five Rust crates and one shared architecture over versioned Linux source trees.

| Component | Ownership |
| --- | --- |
| `flux/env/` (`gflux-manager`) | OCI input, authorized host resources, instance lifecycle and backend process ownership |
| `flux/init/` (`gflux-init`) | Workload launch validation and initialization inside the LibOS, followed by application exec |
| `flux/host/linux/` (`gflux-backend-linux`) | Linux host CPU workers, memory, signals and kmod/UMM integration |
| `backends/monitor/` (`gflux-backend-monitor`) | Privileged monitor boot, page tables, interrupts and timers |
| `abi/` (`gflux-abi`) | Runtime-independent boot/image and bounded launch contracts |
| `kernel/` | Shared `arch/gflux`, Linux 6.6/7.2 source trees, and versioned generic patches |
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

`kernel/arch/gflux/` is the sole architecture implementation. Both
`kernel/linux-6.6/arch/gflux` and `kernel/linux-7.2/arch/gflux` link to it.
ISA and backend code stay in `arch/{x86,riscv}` and `backends/{linux,monitor}`.
Linux API differences live in `versions/{6.6,7.2}` and are selected from the
upstream source version. No kernel-version Kconfig choice is introduced.

Select the LibOS with `KERNEL_VERSION=6.6|7.2`. Each build uses its own
`kernel/linux-<version>`, `kernel/patches/<version>/<backend>` and
`build/<version>/` output. Patches are locked per source tree, so independent
versions can build concurrently. The Linux and monitor profiles for one source
share its lock. Kmod's `KDIR` continues to identify the host kernel, separately
from the LibOS version.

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

## Linux 7.2 port

Both versions have maintained Linux and monitor patch profiles. Shared code
stays in `kernel/arch/gflux`; `versions/<version>` adapts Linux APIs without
creating another architecture. `kernel/patches/7.2/port.json` records the upstream
pin and validation evidence.

The manifests in `tests/ltp/` retain original LTP 20260130 commands. Run them
with `tests/integration/run-ltp-native.py --backend linux|monitor`, then compare
version lanes with `compare-ltp-kernels.py`. Keep the workload binaries, SDK,
init, controller, resources and startup prerequisites identical. The comparison
rejects changed workloads, kernel warnings and newly skipped/failed cases;
skips are never passes.
`timerfd04` needs `--startup-delay-tag timerfd04=12` for its -10s time namespace
offsets. File-cache cases use `--disk-tmp --disk-cache exclusive`.
