<div align="center">

# gFlux

**Linux and unmodified applications on a native Rust kernel inside KVM**

[Try OCI bash](#quick-start) · [Architecture](#architecture) · [Source layout](#source-layout) · [Build](#build) · [Tests and documentation](#tests-and-documentation)

</div>

gFlux pairs a small privileged Rust kernel (**R0**) with a Linux 6.6 runtime
(**R3**). Linux and applications execute at CPL3, with MPK separating their
memory domains. R0 owns privileged hardware, page-table authority and interrupt
delivery. `gflux-env` manages the VM and OCI lifecycle from the physical host.

<p align="center">
  <a href="../artifact/playground/results/20261007-docker-demo/gflux-docker-playground-demo.mp4">
    <img src="../artifact/playground/results/20261007-docker-demo/demo-preview.png" alt="gFlux running Ubuntu bash from a Docker image" width="820">
  </a>
</p>

<p align="center"><sub>Run Ubuntu bash on gFlux from a Docker image · click to play</sub></p>

## Quick start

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
the image filesystem; `gflux-env run-bundle` executes the application under
gFlux. The printed `docker run --runtime=flux` line is the reference interface
from the original Flux repository.

See [Docker / OCI playground usage](playground/docker.md) for host selection,
prepared artifacts, persistent files and VM options.

<details>
<summary>Prepared playground resources</summary>

| Resource | Allocation |
| --- | --- |
| R3 Linux CPUs | 3 |
| R0 sidecar | 1 |
| VM backend | 1 additional physical core |
| Physical CPUs | vCPUs on `2,4,6,8`; backend on `0` |
| Total physical cores | 5 |
| VM RAM / R3 RAM allocation | 5 GiB / 1 GiB |

This is the interactive playground profile. The seventeen-core memory study
uses a separate deployment. Rootfs, recordings and experiment data live outside
the source repository.

</details>

## Architecture

| Component | Execution location | Responsibility |
| --- | --- | --- |
| **R0** | Inside the VM, CPL0 | Privileged CPU state, MM/PCID authority, faults, interrupts and R0 calls. |
| **R3 Linux** | Inside the VM, CPL3 | Linux scheduling, memory management, filesystems and syscall handling. |
| **Applications** | Inside the VM, CPL3 | Unmodified programs in the MPK application domain. |
| **gflux-env** | Physical host Linux | Launch, supervise and tear down the VM and its OCI/backend resources. |
| **oci-init** | Process `/init` inside R3 Linux | Apply OCI mounts, credentials and terminal settings, then execute the application. |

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
gflux-r0/             Rust privileged kernel and R0 unit/boot checks
gflux-r3/             Linux 6.6 tree with the arch/gflux backend
gflux-env/            Host VM/OCI lifecycle CLI
userspace/oci-init/   Production guest init and terminal/stdio transports
scripts/             Build, image preparation and launch entry points
tests/
  r0/                R0 C/assembly boot and optional measurement fixtures
  r3/                Kernel-linked Linux selftests
  abi/               Standalone ABI probes
  unit/              Host-side code and helper checks
  integration/       Real VM and OCI regression drivers
  apps/              Guest application fixtures
  bench/             Measurement drivers
playground/          Interactive examples and usage documentation
patches/linux/       Transactionally maintained generic Linux changes
third-party/glibc/   Pinned Flux-modified guest libc
```

`oci-init` is the guest-side companion to `gflux-env`. Pure Rust tests stay
beside their implementation; R0 boot checks live in `src/boot_tests.rs`.
R3 selftests in `tests/r3/` require `CONFIG_GFLUX_SELFTEST`.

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
| `build/gflux-oci.iso` | R0/R3 image with OCI init. |
| `target/release/gflux-env` | Host lifecycle CLI. |
| `build/glibc-install` | Guest libc and loader. |

The launcher also needs a matching `virtiofsd`. `make build-r3-image` embeds
a small raw-syscall bring-up fixture; use `make build-oci-image` for OCI
applications.

<details>
<summary>Memory, libc and image contracts</summary>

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

The guest libc is [FastLKL/glibc](https://github.com/FastLKL/glibc), pinned to
`4e63d6b48ffcdd1b5e25a95f11d14c70276ef1f8`. Its modified syscall gates are part
of the runtime ABI. It is installed out of tree without changing the host libc;
the resulting libc/loader are for guest execution.

The R3 output is native `gflux.elf`. R0/R3 images must use matching boot and
call ABIs. Generic Linux patches are applied in series and restored after
checks/builds; committed generic sources stay at their pinned base state.
See [Linux import provenance](gflux-r3/GFLUX_BASELINE.md) for supported features.

</details>

## Tests and documentation

`make check` covers patch round trips, Rust format/lints, R0 unit tests and
feature links, and C/ABI/page-table checks. Real VM checks are separate;
[tests/README.md](tests/README.md) lists the required images and driver commands.
Selftests and path probes should be disabled in timing images.

| Topic | Guide |
| --- | --- |
| Implementation ownership | [R3 source layout](gflux-r3/arch/gflux/README.md) |
| Entry and timers | [Native entry protocol](../docs/architecture/native-entry.md) |
| R0 operations | [Call inventory](../docs/architecture/r0-syscall-inventory.md) |
| Executable pages | [Admission and fallback](../docs/architecture/execution-images.md) |
| Pinned performance studies | [Faults](../docs/performance/faults.md), [yield](../docs/performance/yield.md), [TLB scalability](../docs/performance/tlb-scalability-20261006.md) |
| Further design | [Documentation index](../docs/README.md), [design scope](../design.md) |
| R3 density, image seeds and startup | [Measurements and resource audit](../docs/architecture/r3-density-boot.md) |

The linked media and protocol/performance documents are workspace resources
outside this Git repository. Reports refer to their recorded source/configuration.
The older 5418-only bash setup remains in [playground/README.md](playground/README.md);
the AR200CA Docker-image entry above is the current quick-start path.
