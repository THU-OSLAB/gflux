# gFlux

**One gFlux architecture for versioned Linux kernels on host modules or a guest monitor**

[Try OCI bash](#quick-start) · [Architecture](#architecture) · [Source layout](#source-layout) · [Build](#build) · [Tests and documentation](#tests-and-documentation)

gFlux runs one Linux LibOS on two execution backends: a Linux host adapter
and a privileged Rust monitor. OCI preparation and lifecycle ownership live in
`flux/env/`; workload initialization runs inside the LibOS in `flux/init/`.

```text
flux/env/              OCI preparation, resource admission and lifecycle
flux/host/linux/       Rust Linux execution backend
backends/monitor/     Privileged Rust monitor
kernel/               Shared arch/gflux, Linux 6.6/7.2 and versioned patches
flux/init/                 Common workload initialization and exec
abi/                  Shared boot/image and launch contracts
kmod/                 Linux kernel-side interface
```

Select `GFLUX_BACKEND=linux|monitor`, `GFLUX_ARCH=x86|riscv`, and, for Linux,
`GFLUX_MM=kmod|umm`. The monitor supports x86 without hardware UINTR; Linux
supports x86/kmod and RV64/kmod or UMM. `make backend-info` prints the selection.
See [component ownership and backend contracts](BACKENDS.md).
Use `KERNEL_VERSION=6.6|7.2` to select a source tree and isolated build output.
Linux 6.6 and 7.2 have matching selected LTP results on x86/kmod and the
UINTR-free monitor with four LibOS CPUs and MPK. See the
[validation record](kernel/patches/7.2/port.json) for tested scope and TCONF limits.

The monitor runs inside the VM at CPL0. The shared Linux instance and
applications run at CPL3, with MPK separating their memory domains. The Linux
backend supplies the corresponding execution services through its host and
kernel module. Each mode preserves its own privileged-operation ABI.

[![gFlux running Ubuntu bash from a Docker image](playground/assets/demo-preview.png)](playground/assets/gflux-docker-playground-demo.mp4)

[Watch the demo: Ubuntu bash on gFlux from a Docker image](playground/assets/gflux-docker-playground-demo.mp4).

## Quick start

For the host backends, build from this repository (no separate Flux checkout):

```sh
make -j8 build GFLUX_ARCH=x86 GFLUX_BACKEND=linux GFLUX_MM=kmod \
    KERNEL_VERSION=7.2 KCONFIG=native_full_defconfig SMP=1 MAX_CPUS=4 MPK=1
make -j8 build GFLUX_ARCH=riscv GFLUX_BACKEND=linux GFLUX_MM=kmod \
    CROSS_COMPILE=riscv64-linux-gnu- SMP=1 MAX_CPUS=4 MPK=1
make -j8 build GFLUX_ARCH=riscv GFLUX_BACKEND=linux GFLUX_MM=umm \
    CROSS_COMPILE=riscv64-linux-gnu- SMP=1 MAX_CPUS=4 UPF_TLB=utlbflush-sync
```

For the prepared x86 guest playground:

From a workstation terminal in this repository:

```sh
./scripts/playground-docker.sh ubuntu:22.04 -- /bin/bash --noprofile --norc -i
```

The prepared playground connects to **AR200CA** (`tiankaifu@100.100.0.18`),
exports the Docker image to an independent OCI rootfs, prints the launch
command, and opens interactive bash under gFlux.

| Action | Behavior |
| --- | --- |
| `exit` or Ctrl-D | End the guest bash session and return to the host. |
| Files in `/work` | Persist in this playground's exported rootfs. |
| `--prepare` | Export the image and write the bundle without starting a VM. |
| `--details --print-command` | Show the OCI configuration and relative launch command. |
| `--quiet` | Keep backend diagnostics in a log file. |

```sh
./scripts/playground-docker.sh --details --print-command ubuntu:22.04
```

Options precede the image name; the guest program follows `--`. Docker supplies
the image filesystem; `gflux-manager run-bundle` executes the application under
gFlux. The printed `docker run --runtime=flux` line is the reference interface
from the original Flux repository.

See [Docker / OCI playground usage](playground/docker.md) for host selection,
prepared artifacts, persistent files and VM options.

### Prepared playground resources

| Resource | Allocation |
| --- | --- |
| R3 Linux CPUs | 3 |
| R0 sidecar | 1 |
| VM backend | 1 additional physical core |
| Physical CPUs | vCPUs on `2,4,6,8`; backend on `0` |
| Total physical cores | 5 |
| VM RAM / R3 RAM allocation | 5 GiB / 1 GiB |

This is the interactive playground profile. The seventeen-core memory study
uses a separate deployment. Rootfs and experiment data live outside the source repository.

## Architecture

| Component | Execution location | Responsibility |
| --- | --- | --- |
| **monitor backend** | VM, CPL0 | Privileged CPU state, MM/PCID authority, faults and interrupts. |
| **Linux backend** | Linux host, CPL3 | CPU workers, shared memory, signals and kmod/UMM integration. |
| **LibOS Linux** | CPL3 on either backend | Linux scheduling, memory management, filesystems and syscall handling. |
| **Applications** | LibOS userspace | Unmodified programs in the MPK application domain. |
| **manager** | Host | Prepare OCI resources, launch and supervise backend instances. |
| **init** | LibOS process | Apply namespaces, mounts, identity, limits and terminal settings, then execute the application. |

R0 and the MPK-protected R3 kernel form the trusted computing base. R0 checks
the saved execution domain before privileged operations; R3 uses uaccess for
application pointers. Executable admission, return/notification ownership,
root generations, TLB completion and page-table retirement remain enforced.

Dormant private roots switch to the permanent kernel root and validate their
PCID generation on rebind. Independent private TLB transactions reserve only
the target mailbox set; shared mappings and CPU retirement retain exclusive
fences through acknowledgement.

## Source layout

```text
abi/                 Shared boot, image and workload launch contracts
flux/env/             OCI preparation and backend lifecycle (Rust)
flux/init/                Container initialization, stdio/tty and exec (Rust)
flux/host/linux/      Linux host execution backend (Rust and entry assembly)
backends/monitor/    Privileged monitor backend (Rust and entry assembly)
kernel/              Shared arch/gflux plus linux-6.6 and linux-7.2 trees
include/             Shared Linux/kmod ABI and RV64 instruction wrappers
kmod/                x86 and RV64 host module
scripts/             Build and image preparation entry points
tests/               ABI, unit, monitor, LibOS and application regressions
playground/          Interactive examples
patches/             Transactional generic Linux patch profiles
third-party/glibc/   Pinned LibOS libc
```

Rust tests stay beside their implementation. Kernel-linked selftests in
`tests/libos/` require `CONFIG_GFLUX_SELFTEST`.

## Build

The quick start uses prepared artifacts. To build new artifacts, run on the
selected build/VM host with Rust, a C toolchain, QEMU/KVM, GRUB BIOS tools,
xorriso and mtools installed:

```sh
git submodule update --init third-party/glibc
make doctor
make check
make build-glibc
GFLUX_R3_MEMORY=1G make build-oci-image
```

| Output | Purpose |
| --- | --- |
| `build/<version>/gflux-oci.iso` | R0/R3 image with OCI init. |
| `target/release/gflux-manager` | Host lifecycle CLI. |
| `build/glibc-install` | Guest libc and loader. |

The launcher also needs a matching `virtiofsd`. `make build-libos-image` embeds
a small raw-syscall bring-up fixture; use `make build-oci-image` for OCI
applications.

### Memory, libc and image contracts

`GFLUX_R3_MEMORY` writes the R3 RAM allocation into the ISO's Multiboot command line.
QEMU must provide enough contiguous high RAM above the PCI aperture. The
prepared 1-GiB allocation uses a 5-GiB VM; a 16-GiB allocation typically uses a 32-GiB VM.
R0 rejects an allocation that cannot be backed. Record the actual `Linux RAM allocation`
and R3 `MemTotal` when comparing deployments.

`GFLUX_R3_MEMORY` declares the R3 GPA RAM capacity; it does not pre-populate
that many host pages. R0 initializes the live bootstrap tables and ELF state,
and Linux initializes ordinary pages when needed. There is no separate
initial-RAM parameter. A minimum 32-MiB region is supported for small boot
profiles; application memory requirements still apply. See the
[small-memory and backing measurements](../docs/performance/r3-low-memory-20261009.md)
for the distinction between declared RAM, resident backing and total footprint.

The shared libc is [FastLKL/glibc](https://github.com/FastLKL/glibc), pinned to
`f3f5b1d9860392cace394934c3022fcb8d50cba1`. Compared with the former guest pin,
this adds only RV64 syscall/context gate fixes; x86 sources are identical.
Its modified syscall gates are part
of the runtime ABI. It is installed out of tree without changing the host libc;
the resulting libc/loader are for guest execution.

The R3 output is native `gflux.elf`. R0/R3 images must use matching boot and
call ABIs. Generic Linux patches are applied in series and restored after
checks/builds; committed generic sources stay at their pinned base state.
See [Linux import provenance](linux/GFLUX_BASELINE.md) for supported features.

## Tests and documentation

`make check` covers patch round trips, Rust format/lints, R0 unit tests and
feature links, and C/ABI/page-table checks. Real VM checks are separate;
[tests/README.md](tests/README.md) lists the required images and driver commands.
Selftests and path probes should be disabled in timing images.

| Topic | Guide |
| --- | --- |
| Implementation ownership | [R3 source layout](kernel/arch/gflux/README.md) |
| Entry and timers | [Native entry protocol](../docs/architecture/native-entry.md) |
| R0 operations | [Call inventory](../docs/architecture/r0-syscall-inventory.md) |
| Executable pages | [Admission and fallback](../docs/architecture/execution-images.md) |
| Pinned performance studies | [Faults](../docs/performance/faults.md), [yield](../docs/performance/yield.md), [TLB scalability](../docs/performance/tlb-scalability-20261006.md) |
| Further design | [Documentation index](../docs/README.md), [design scope](../design.md) |
| R3 density, image seeds and startup | [Measurements and resource audit](../docs/architecture/r3-density-boot.md) |

The demo media is included under `playground/assets/`. The linked protocol
and performance documents are workspace resources outside this Git repository.
Reports refer to their recorded source/configuration.
The older 5418-only bash setup remains in [playground/README.md](playground/README.md);
the AR200CA Docker-image entry above is the current quick-start path.
