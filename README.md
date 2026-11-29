# gFlux

A secure container that runs inside one VM, comparable to gVisor in a VM.
gFlux runs a Linux LibOS as **L2** and delegates privileged CPU and memory
operations to one of two **L1** implementations.

## Layers

| Layer | Implementation | Responsibility |
| --- | --- | --- |
| **L1 `linux`** | `l1/linux` (LibOS process and kernel module) | Linux worker threads, shared memory, signals, timers and the kernel-module interface. |
| **L1 `uos`** | `l1/uos` (privileged kernel) | Boot, page tables, PCID handling, faults, interrupts and L1 calls for L2. |
| **L2** | `l2/arch/gflux` on `l2/linux` (Linux 7.2) | Scheduling, memory management, filesystems, syscalls and device drivers of the LibOS. |
| **manager** | `manager` | OCI preparation, resource admission and instance lifecycle. |
| **init** | `init` | Namespace, mount, identity, limit and terminal setup inside L2, then exec. |

`GFLUX_L1=linux|uos` selects the L1 implementation. L2 is one Linux tree
(`l2/linux`) with the gFlux architecture at `l2/arch/gflux`, which the source
tree reaches through the `arch/gflux` symlink. The architecture has a single
Kconfig, a single Makefile and one `l2/arch/gflux/l1/<implementation>`
directory per L1 implementation.

L2 does not depend on UINTR, MPK or binary rewriting for isolation:
applications are separated from L2 by page tables, and application entry
(syscall, fault, interrupt) goes through the L1 switcher.

## Source layout

```text
abi/            shared boot, image and launch contracts
init/           container initialization, stdio/tty and exec
manager/        OCI preparation and instance lifecycle
  crates/host/    host OS adaptation (process, console, storage)
  crates/vm/      QEMU lifecycle and QMP
l1/linux/       L1 Linux: src/ (LibOS runtime and host process) and kmod/
l1/uos/         L1 uos: privileged kernel
l2/arch/gflux/  LibOS architecture: Kconfig, arch/x86, l1/{linux,uos}, include/
l2/linux/       Linux 7.2 source tree
l2/patches/     downstream patch series: linux/ and uos/
include/        shared gFlux ABI headers used by L1 and the kernel module
scripts/        build, patch and image entry points
playground/     interactive examples
third-party/glibc/ pinned LibOS libc
```

## Build

Build on a Linux host with Rust, a C toolchain, QEMU/KVM and the GRUB BIOS
tools (`grub-mkrescue`, `xorriso`, `mtools`). `make doctor` checks the host.

L1 `linux` builds the L2 image as `libgflux-linux.so`, the L1 Linux runtime
and the kernel module:

```sh
make -j24 build GFLUX_L1=linux KCONFIG=native_full_defconfig SMP=1 MAX_CPUS=4 MPK=1
make kmod GFLUX_L1=linux                     # against the running host kernel
```

L1 `uos` builds the L2 image and the uos Multiboot kernel, and packages them
into an ISO:

```sh
make build-libos-image GFLUX_L1=uos          # L2: build/uos/libos-image/gflux.elf
make build-uos GFLUX_L1=uos                  # uos: build/uos/gflux-uos.iso
make build-oci-image GFLUX_L1=uos            # OCI initramfs image
```

| Output | Purpose |
| --- | --- |
| `build/linux/gflux-l1-linux` | L1 Linux runtime process |
| `build/linux/libgflux-linux.so` | L2 image loaded by the L1 Linux runtime |
| `build/uos/gflux-uos.iso` | uos L1 kernel image |
| `build/uos/gflux-uos-l2.iso` | uos L1 kernel with an L2 module |
| `build/uos/gflux-oci.iso` | OCI bootstrap image |
| `target/release/gflux-manager` | host lifecycle CLI |

`make info` prints the selected L1 implementation, build directory and L2
source. Build output defaults to `build/<l1>`; `BUILD_DIR` overrides it.

## Manager CLI

```sh
gflux-manager run-bundle --l1 linux --bundle DIR --kernel LIBOS_SO --init INIT \
    --runtime LIBC_DIRECTORY --host-cpus LIST
gflux-manager run-uos --image build/uos/gflux-uos.iso --cpus N --memory SIZE
gflux-manager doctor
```

`--l1 linux|uos` selects the L1 implementation; `run-bundle` prepares the OCI
resources for either one. A container's OCI runtime lifecycle (`create`,
`start`, `state`, `kill`, `delete`) is served by `gflux-runtime`, whose
implementation lives in the manager library (`manager/src/runtime/`).

## Patch series

`l2/patches/linux` and `l2/patches/uos` hold the downstream series for the two
L1 implementations. `scripts/flux-kernel-patches.sh` applies them in a
reversible transaction that also locks the source tree; builds enter that
transaction automatically and restore the base tree afterwards.

## Tests

Rust unit tests live beside their code (`cargo test`). ABI, VM, OCI, LTP and
benchmark tests live outside this repository, together with the documents that
describe them.

## Reference

- `l2/arch/gflux/README.md`: L2 architecture layout.
- `l1/linux/README.md` and `l1/linux/src/host/README.md`: L1 Linux runtime.
- `l1/linux/kmod/README.md`: L1 Linux kernel module.
- `manager/README.md`: manager and OCI lifecycle.
- `playground/README.md`: interactive Docker/OCI playground.
