# gflux

A secure container that runs inside one VM, comparable to gVisor in a VM.
gflux runs a Linux guest kernel in a deprivileged domain and delegates
privileged CPU and memory operations to one of two **host** implementations.

## Layers

| Layer | Implementation | Responsibility |
| --- | --- | --- |
| **host `linux`** | `host/linux` (guest process and kernel module) | Linux host thread threads, shared memory, signals, timers and the kernel-module interface. |
| **host `uos`** | `host/uos` (privileged kernel) | Boot, page tables, PCID handling, faults, interrupts and host calls for the guest. |
| **guest** | `guest/arch/gflux` on `guest/linux` (Linux 7.2) | Scheduling, memory management, filesystems, syscalls and device drivers of the guest kernel. |
| **manager** | `manager` | OCI preparation, resource admission and instance lifecycle. |
| **init** | `init` | Namespace, mount, identity, limit and terminal setup inside the guest, then exec. |

`host` is the privileged layer under the guest. `GFLUX_HOST=linux|uos` selects
its implementation. The guest is one Linux tree (`guest/linux`) with the gflux
architecture at `guest/arch/gflux`, which the source tree reaches through the
`arch/gflux` symlink. The architecture has a single Kconfig, a single Makefile
and one `guest/arch/gflux/host/<implementation>` directory per host
implementation.

gflux does not use user interrupts, protection keys or binary rewriting for
isolation. Application isolation is provided by the host switcher: each
application runs on its own page tables and every application entry (syscall,
fault, interrupt) goes through the switcher. The switcher is being implemented
for `host/linux` first and for `host/uos` afterwards. Until it lands, `uos` is
only a trusted bring-up target and does not isolate an application from the
guest kernel: the application page table copies the guest kernel half and
those kernel PTEs remain user-accessible.

## Source layout

```text
abi/                shared boot, image and launch contracts
  include/gflux/      C ABI headers for the linux and uos hosts
init/               container initialization, stdio/tty and exec
manager/            OCI preparation and instance lifecycle
  crates/platform/    platform adaptation (process, console, storage)
  crates/vm/          QEMU lifecycle and QMP
host/linux/         host Linux: src/ (host process and guest loader) and kmod/
host/uos/           host uos: privileged kernel
guest/arch/gflux/   guest architecture: Kconfig, host/{linux,uos}, include/
guest/linux/        Linux 7.2 source tree
guest/patches/      downstream patch series: linux/ and uos/
scripts/            build, patch and image entry points
playground/         Docker/OCI playground notes and assets
third-party/glibc/  pinned guest libc
```

## Build

Build on a Linux machine with Rust, a C toolchain, QEMU/KVM and the GRUB BIOS
tools (`grub-mkrescue`, `xorriso`, `mtools`). `make doctor` checks the machine.

The `linux` host implementation builds the guest image as
`libgflux-linux.so`, the host runtime and the kernel module:

```sh
make -j24 build GFLUX_HOST=linux KCONFIG=linux_full_defconfig SMP=1 MAX_CPUS=4
make kmod GFLUX_HOST=linux                   # against the running kernel
```

The `uos` host implementation builds the guest image and the uos Multiboot
kernel, and packages them into an ISO:

```sh
make build-guest-image GFLUX_HOST=uos        # guest: build/uos/guest-image/gflux.elf
make build-uos GFLUX_HOST=uos                # uos: build/uos/gflux-uos.iso
make build-oci-image GFLUX_HOST=uos          # OCI initramfs image
```

`build-guest-image` embeds an initramfs only when `GFLUX_INITRAMFS_SOURCE`
names one.

| Output | Purpose |
| --- | --- |
| `build/linux/gflux-host-linux` | host Linux runtime process |
| `build/linux/libgflux-linux.so` | guest image loaded by the host Linux runtime |
| `build/uos/gflux-uos.iso` | uos kernel image |
| `build/uos/gflux-uos-guest.iso` | uos kernel with a guest module |
| `build/uos/gflux-oci.iso` | OCI bootstrap image |
| `target/release/gflux-manager` | lifecycle CLI |

`make info` prints the selected host implementation, build directory and guest
source. Build output defaults to `build/<host>`; `BUILD_DIR` overrides it.

## Manager CLI

```sh
gflux-manager run-bundle --host linux --bundle DIR --kernel GUEST_SO --init INIT \
    --runtime LIBC_DIRECTORY --host-cpus LIST
gflux-manager run-uos --image build/uos/gflux-uos.iso --cpus N --memory SIZE
gflux-manager doctor
```

`--host linux|uos` selects the host implementation; `run-bundle` prepares the
OCI resources for either one. A container's OCI runtime lifecycle (`create`,
`start`, `state`, `kill`, `delete`) is served by `gflux-runtime`, whose
implementation lives in the manager library (`manager/src/runtime/`).

## Patch series

`guest/patches/linux` and `guest/patches/uos` hold the downstream series for the
two host implementations. `scripts/gflux-kernel-patches.sh` applies them in a
reversible transaction that also locks the source tree; builds enter that
transaction automatically and restore the base tree afterwards.

## Tests

All tests except inline Rust unit tests live in the separate repository
`~/gflux-project/tests` on oslab.

## Reference

- `guest/arch/gflux/README.md`: guest architecture layout.
- `host/linux/README.md`: host Linux runtime.
- `host/linux/kmod/README.md`: host Linux kernel module.
- `manager/README.md`: manager and OCI lifecycle.
- `playground/docker.md`: Docker/OCI bash playground.
