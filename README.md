# gFlux

gFlux runs Linux and unmodified applications inside a KVM VM with a small
privileged Rust kernel. **R0** owns hardware, page tables and interrupt delivery;
**R3** is the Linux runtime, executing alongside applications at CPL3 with MPK
separating the application and kernel domains.

The runtime keeps Linux process, memory, filesystem and syscall behavior while
providing native entry paths, direct fault handling and multicore translation
consistency. The host-side `gflux-env` CLI manages the VM and OCI lifecycle.

## Docker / OCI playground

Run this from a workstation terminal in the repository:

```sh
./scripts/playground-docker.sh ubuntu:22.04 -- /bin/bash --noprofile --norc -i
```

The prepared playground connects to **AR200CA** (`tiankaifu@100.100.0.18`).
It exports the Docker image into an independent OCI rootfs, prints the full
launch command, starts gFlux, and opens interactive bash. `exit` or Ctrl-D returns
to the host; `/work` files and bash history persist in the playground rootfs.

Docker supplies the image filesystem; the application runs through
`gflux-env run-bundle` under gFlux. The displayed `docker run --runtime=flux`
command is the reference interface from the original Flux repository.

To inspect the OCI configuration and command before launching:

```sh
./scripts/playground-docker.sh --details --print-command ubuntu:22.04
```

Use `--prepare` to export/configure only. Options precede the image name;
the guest command follows `--`. See [playground usage](playground/docker.md)
for host selection, prepared artifacts, persistent files and VM options.

[![Docker/OCI bash demonstration](../artifact/videos/gflux-docker-playground-20261007/demo-preview.png)](../artifact/videos/gflux-docker-playground-20261007/gflux-docker-playground-demo.mp4)

The demo is a real PTY recording with automated input, shown at 1.5× speed.
It includes Docker export, OCI configuration, the complete startup command,
Ubuntu bash, pipelines, file writes, child processes and clean exit.
[Full recording](../artifact/videos/gflux-docker-playground-20261007/gflux-docker-playground-full.mp4)
and [raw terminal replay](../artifact/videos/gflux-docker-playground-20261007/session.cast)
are available in this workspace; recordings and experiment data stay outside
the source repository.

The prepared profile uses **three R3 workers + one R0 sidecar + one VM backend**:
five physical cores total. Its four vCPUs map to host CPUs `2,4,6,8`, with backend
CPU `0`. VM RAM is 5 GiB and the R3 RAM lease is 1 GiB. These are playground
resources, not the seventeen-core memory-performance comparison.

## Components

| Path | Responsibility |
| --- | --- |
| `gflux-r0/` | Privileged Rust kernel: CPU state, MM/PCID authority, faults, interrupts and R0 calls. |
| `gflux-r3/` | Linux 6.6 tree with the `arch/gflux` backend. |
| `gflux-env/` | VM lifecycle CLI running on the physical Linux host, outside the VM. |
| `userspace/oci-init/` | Production `/init` inside R3 Linux: OCI mounts, credentials, terminal setup and application execution. |
| `scripts/` | Build, image preparation and launch entry points. |
| `tests/` | Unit/ABI checks, guest selftests, application fixtures and integration drivers. |
| `playground/` | Interactive examples and usage documentation. |
| `patches/linux/` | Maintained generic Linux changes, applied transactionally for builds/checks. |
| `third-party/glibc/` | Pinned Flux-modified guest libc. |

`oci-init` is the guest-side companion to `gflux-env`, not an application test
or a host filesystem backend. R0 boot tests live in `src/boot_tests.rs`; linked
R3 selftests live in `tests/r3/` and require `CONFIG_GFLUX_SELFTEST`.

## Build on the VM test host

The workstation playground uses prepared artifacts. To build new artifacts,
run the following on the selected build/VM host with Rust, a C toolchain,
QEMU/KVM, GRUB BIOS tools, xorriso and mtools installed:

```sh
git submodule update --init third-party/glibc
make doctor
make check
make build-glibc
GFLUX_R3_MEMORY=1G make build-oci-image
```

The OCI build produces `build/gflux-oci.iso` and `target/release/gflux-env`.
A matching `virtiofsd` binary is also required by the launcher. The default
`make build-r3-image` instead embeds a small raw-syscall bring-up fixture;
use `make build-oci-image` for OCI applications.

`GFLUX_R3_MEMORY` selects the R3 RAM lease in the ISO's Multiboot command line.
QEMU must provide enough contiguous high RAM above the PCI aperture: the
prepared 1-GiB lease uses a 5-GiB VM; a 16-GiB lease typically uses a 32-GiB VM.
R0 rejects a lease that cannot be backed. Record the actual `Linux RAM lease`
and R3 `MemTotal` when comparing deployments.

The guest libc is [FastLKL/glibc](https://github.com/FastLKL/glibc), pinned to
`4e63d6b48ffcdd1b5e25a95f11d14c70276ef1f8`. Its modified syscall gates are part
of the runtime ABI. Builds install it into `build/glibc-install` without changing
the host libc; the resulting libc/loader are for guest execution.

The R3 output is native `gflux.elf`. R0 and R3 images must use matching boot and
call ABIs. Generic Linux patch files are applied in series and restored after
checks/builds; keep the committed generic sources at their pinned base state.
Import provenance and supported features are documented in
[gflux-r3/GFLUX_BASELINE.md](gflux-r3/GFLUX_BASELINE.md).

## Correctness and protocols

`make check` is the precommit gate: patch round trips, Rust formatting/lints,
R0 unit tests and feature links, and C/ABI/page-table checks. It does not boot
a VM. Real guest checks are separate; their commands and required images are
listed in [tests/README.md](tests/README.md).

R0 and the MPK-protected R3 kernel form the trusted computing base. R0 checks
the saved execution domain before privileged operations; R3 uses uaccess for
application pointers. Root/generation validation, executable admission,
notification/return ownership, TLB completion and page-table retirement remain
part of the correctness contract.

Dormant private roots switch to the permanent kernel root and validate their
PCID generation on rebind. Independent private TLB transactions reserve only
the target mailbox set; shared mappings and CPU retirement retain exclusive
fences through acknowledgement.

Implementation and measurement details are kept in the workspace documentation:

- [R3 source ownership](gflux-r3/arch/gflux/README.md).
- [Entry and timer protocol](../docs/architecture/native-entry.md).
- [R0 call inventory](../docs/architecture/r0-syscall-inventory.md).
- [Execution admission and fallback](../docs/architecture/execution-images.md).
- [Fault measurements](../docs/performance/faults.md) and [yield analysis](../docs/performance/yield.md).
- [TLB scalability study](../docs/performance/tlb-scalability-20261006.md).
- [Documentation index](../docs/README.md) and [design scope](../design.md).

Performance reports refer to their recorded source/configuration. They are not
fresh measurements of every later checkout. Selftests and path probes should be
disabled in timing images. The older 5418-only bash setup remains documented in
[playground/README.md](playground/README.md); the prepared AR200CA Docker-image
entry above is the current quick-start path.
