# gFlux

Source repository for the gFlux native guest-kernel and Linux-runtime work.

## Source layout

- `gflux-r0/`: Rust guest kernel.
- `gflux-r3/`: Linux tree with the `arch/gflux` backend.
- `gflux-env/`: Rust host-side CLI.
- `userspace/oci-init/`: guest userspace OCI init and its virtio transports.
- `scripts/`: production build and launch entry points.
- `tests/`: application tests, standalone ABI checks, and test drivers.
- `third-party/glibc/`: the original Flux-modified glibc (Git submodule).

R0's privileged x86 sources are flat under `gflux-r0/src/`, with reusable
policy in `gflux-r0/src/lib/` and feature-gated Rust timing probes in `src/perf/`.
Modules use direct responsibility names
(`cpu.rs`, `exception.rs`, `mm.rs`, `syscall.rs`). The coupled AP/notification state machines remain in
`smp.rs`; `boot_tests.rs` contains the bootstrap checks. R3 C callers use
`arch/gflux/include/asm/r0_call.h` for tagged native SYSCALL operations, including
notification sends. `syscall.rs` owns MSR setup, shared authorization and operation
dispatch. Handler registration and notification polling use that same gateway.
Boot ABI version 7 rejects mixed R0/R3 transport versions; there are no legacy
INT registration/poll aliases. Poll can replace RIP/RSP to enter a notification
handler: R0 uses its checked IRET exit for that transfer, while an empty poll
uses SYSRET. The remaining software INT gates belong only to R0 bootstrap
selftests, not the native R3 interface. Ordinary operation numbers are dense
(1–23), with `NotifySend` fixed at `0x100`. CPU registration publishes notification,
exception and return state together; IRQ binding returns its MSI message directly.

Kernel-linked R3 tests live in `tests/r3/`; Kbuild selects them
with `CONFIG_GFLUX_SELFTEST` and writes objects to the selected `O=` directory.
Project-level `tests/abi/` contains standalone ABI checks, while `tests/apps/`
contains guest programs, init fixtures and launch data. Test and benchmark
drivers are grouped under `tests/unit`, `tests/integration` and `tests/bench`; production build and
launch scripts remain in `scripts/`. OCI init is a guest application, not an
architecture host-filesystem backend.

R3 entry ownership is explicit: `kernel/irq.c` handles notifications,
`kernel/exception.c` handles synchronous faults, `kernel/fpu.c` owns FPU
lifecycle, and `kernel/return.c` implements the committed return protocol.
`mm/return.c` owns task/mm restore mappings and deferred reclamation.
IRQ and exception source classification is shared in `include/asm/entry.h`.
See [R3 entry and timer protocol](../docs/architecture/native-entry.md).
The [R3 source-layout guide](gflux-r3/arch/gflux/README.md) documents file
ownership, include groups and remote-generated local `compile_commands.json`.

The default build is the native x86-64 `gflux.elf`, not a host-linkable
`gflux.o`. There is one native `defconfig`, no PE output or Env syscall ABI.
FNET and SPDK sources and headers remain in place; this cleanup does not
enable or validate those legacy backends.

## Build and checks

To try interactive OCI bash on 5418, run `./scripts/playground.sh` from a
local terminal. It deploys, builds remotely and starts an independent home-based
playground; see [playground instructions](playground/README.md).

R0's Rust boot checks live together in `src/boot_tests.rs`; pure unit tests use `#[cfg(test)] mod tests` beside their implementation.
Rust performance instrumentation stays in `gflux-r0/src/perf/`. C/assembly payloads
live in `tests/r0/bootstrap/` and `tests/r0/perf/`. Its sole IPI microbenchmark is
`ipi-bench`, driven by `tests/bench/bench-ipi.sh`; see [measurement boundaries](../docs/benchmarks/ipi.md).
The raw and old bootstrap IPI timing loops are retired, not compatibility modes.

```sh
make doctor
make check
make build-r3-image
```

Run scripts describe their required environment variables. Linux import
provenance remains in `gflux-r3/GFLUX_BASELINE.md`.

For an OCI image with a high-RAM R3 lease, set `GFLUX_R3_MEMORY=16G` when
running `scripts/build-oci-image.sh` and give QEMU enough RAM above its PCI
aperture (for example, `--memory 32G`). The build writes
`gflux.r3_mem=16G` into the ISO's Multiboot command line; change the value
without changing the R0/R3 memory layout. R0 selects a backed, contiguous
2-MiB-aligned region from the Multiboot E820 map and fails at boot if the
request cannot fit. Without this parameter, the legacy low-RAM lease is
retained. The R0 supervisor alias covers addresses through 64 GiB, using
1-GiB leaves above the 4-GiB PCI aperture; hosts must expose `pdpe1gb`.
The address range is a mapping ceiling, not an automatic 64-GiB allocation.
Record the actual `Linux RAM lease` line and R3 `MemTotal` for every run.

gFlux kernels default to `CONFIG_GFLUX_COMPACT_CODE=y`: SMP small PIC uses GOT
references for zero-based per-CPU symbols; UP uses image-relative symbols.
The linker enforces an image size below 2 GiB. Modules retain their large
non-PIC model. Disable this option for
comparisons against the previous large PIC kernel. Performance images should
disable `CONFIG_GFLUX_SELFTEST` and the MM probe options.
See [fault-path performance validation](../docs/performance/faults.md) for the
controlled LMbench comparison, remaining gaps and correctness evidence.
See [yield optimization and validation](../docs/performance/yield.md) for FPU/rseq
changes, UP/SMP attribution and the distinct measurement profiles. MPK and
automatic glibc rseq registration remain enabled. Test entry points are grouped
under [tests](tests/README.md); [maintained documentation](../docs/README.md)
replaces the old experiment journals in the test tree.

`make check` and the R3 build script verify `patches/linux/restored.sha256`:
23 named generic bases have been restored byte-for-byte to Linux v6.6,
including upstream whitespace. The checksum checker verifies the virtual base
for a file covered by a maintained patch, preserving its pin while the build
transaction is applied. They cover procfs, standard init console setup,
the page allocator/GFP flags, task stacks, per-CPU setup, filesystem I/O,
retired runtime fields and IRQ-yield hooks, and eventpoll; provenance
and limits are listed in `gflux-r3/GFLUX_BASELINE.md`. These checks do not cover
the entire imported Linux delta. The obsolete NOMMU host-smaps proxy and
uncalled projection hooks are removed. `GFLUX_FORK_STATS`, whose old projection
phases no longer had callers, is retired; native path measurements continue
to use `GFLUX_PATH_STATS` below.

Both checks also validate all maintained patches in `patches/linux/series`.
The committed Linux tree contains the unpatched source for these files. `make
check`, `make check-r3-abi`, and the R3 build script apply the ordered series
for their work and restore the source afterward. Keep generic Linux changes in
the patch files so a clean checkout starts from one consistent base state.
The Linux 6.6 compatibility target accepts failures that the unmodified 6.6
kernel also has. The later generic backports `0005`–`0010` and `0012` remain
as provenance files but are excluded from the default series; they must not be
applied solely to turn those LTP results green. Patch `0011` stays in the
series for the configuration with transparent huge pages disabled and does not
change the default THP-enabled runtime path.
Patch `0014` connects ordinary Linux page migration to gFlux's execution-page
admission. Compaction otherwise turns a previously admitted anonymous code
page into XOL execution after its PFN changes, causing severe overhead in
`hugefork02`. The architecture preserves a per-PTE token only for ordinary
private read-only executable anonymous pages. Restoration requires the original
migration PFN, both locked base folios, matching destination PFN and identical
page bytes; every mapping still passes the normal page-table and physical-range
checks. Failed migration can restore the original folio. Unsupported mappings
retain normal admission. This hook preserves Linux compaction rather than
disabling it or changing LTP's timeout.
The native `arch/gflux/configs/defconfig` expands to the supported features
enabled by the Flux AE LTP config at commit `4d7a5a7e`, plus gFlux-specific
options. It keeps `CONFIG_GFLUX_MPK=y` and Flux's four 1 GiB RAM disks.
The R3 image build still selects the required OCI device and console options;
LTP fixtures supply guest device nodes and module indexes separately.
The scheduler hook defaults to upstream cache-local wake-list behavior;
gFlux selects direct activation within one LLC while retaining cross-cache
offload and all existing scheduler synchronization. It does not change R0 ABI.

## Flux glibc

The runtime libc is [FastLKL/glibc](https://github.com/FastLKL/glibc), pinned
to `4e63d6b48ffcdd1b5e25a95f11d14c70276ef1f8`, the same revision as the
original Flux repository. Its modified syscall gates at `0x100000` and
`0x100008` are part of the runtime ABI; do not replace it with stock glibc.

```sh
git submodule update --init third-party/glibc
make build-libc-init
GFLUX_INITRAMFS_SOURCE="$PWD/build/libc-rootfs" make build-r3-image
```

The dependency is built out of tree in `build/glibc` and installed into
`build/glibc-install`, without modifying its source or the host libc.
`GFLUX_BUILD_JOBS` controls parallelism. These binaries are guest-only;
do not run them or their dynamic loader directly on the host. Cross-build
mode also prevents install-time execution of the patched `ldconfig`.

`scripts/build-libc-init.sh` defaults to the patched libc and links its CRT
and static archive explicitly. `GFLUX_LIBC_KIND=musl` or `system` selects
supplementary compatibility fixtures, not the formal Flux runtime baseline.
Use `GFLUX_LIBC_ROOTFS` to keep those fixtures in separate output directories.
The default `make build-r3-image` payload remains the small raw-syscall
bring-up fixture; use the explicit initramfs above for Flux glibc testing.

## Guest regressions

Use `CONFIG_GFLUX_SELFTEST=y` for Linux boot checks and a dedicated output
directory per configuration. Run MPK-on and MPK-off images separately.

```sh
GFLUX_R3_IMAGE_OUTPUT="$PWD/build/r3-mpk-image" make build-r3-image
GFLUX_R3_ELF="$PWD/build/r3-mpk-image/gflux.elf" make build-r0
GFLUX_IMAGE="$PWD/build/gflux-with-r3.iso" GFLUX_CPUS=4 \
  GFLUX_ACCEL=kvm GFLUX_RUN_TIMEOUT=30s \
  GFLUX_EXPECT_R3_MPK=1 tests/integration/smoke-r0.sh
```

For the libc fixture, build with
`GFLUX_INITRAMFS_SOURCE="$PWD/build/libc-rootfs"` and add
`GFLUX_EXPECT_R3_LIBC=1` to the smoke command. Guest and OCI driver requirements
are listed in [tests/README.md](tests/README.md); each driver documents its
arguments with `--help`. Performance runs need matching images, runtime,
CPU pinning and a quiet host; boot checks are not performance measurements.

## OCI hostfs cache contracts

OCI bind exports default to `mutable` (`virtiofsd --cache never`): host changes
are permitted, but shared mmap is not promised. For a guest-owned data tree,
opt in through this annotation on an otherwise ordinary bundle config:

```json
{
  "annotations": {
    "org.gflux.hostfs.bind-cache": "[{\"destination\":\"/scratch\",\"cache\":\"exclusive\"}]"
  }
}
```

Each entry must identify one unique bind-mount destination. `exclusive` uses
`cache auto`; the caller must prevent host/other-VM writers for the export's
entire lifetime. `immutable` uses `cache always`, requires a `ro` mount and a
publication never modified in place while exported. These are explicit caller
contracts, not enforced host inode locks. Neither mode enables writeback or
`allow-mmap`. Backend namespace/seccomp isolation and backend/guest read-only
enforcement remain enabled. The dedicated OCI root keeps its existing exclusive
contract; the annotation only selects bind policies.

Cached sources may not overlap other exported trees, except when both exports
are immutable and read-only. Canonical paths catch symlink aliases; callers
must also exclude hard-link aliases and external writers. Invalid, duplicate,
missing-target, non-bind or immutable-writable selections fail before launch.

Compile `tests/apps/hostfs-cache.c` with
`cc -O2 -Wall -Wextra -Werror` into the dedicated bundle, then run it with
`mutable` or `exclusive` as argv[1] and a fresh host directory bound at `/tmp`.
The former must reject shared mmap; the latter checks shared views, fork,
msync/fsync, truncate/SIGBUS, extension and rename/link/unlink. After the VM
exits, inspect `result.bin` (8192 bytes, `X` at offset 0, `Z` at 4096, zeros
after 4096), then use that stable tree read-only with `immutable` to verify
shared reads and denied writes. Readback is not a crash-durability test.

## Flux Domain trust contract

R0 and the MPK-protected R3 Flux Linux kernel are one trusted computing base;
App is untrusted. CPL3 alone does not identify App authority. R0 authenticates
the saved execution domain before dispatching privileged syscalls. R3 must use
uaccess for App pointers and pass only live, kernel-owned buffers to R0.

Trusted R3 constructs native page tables and keeps kernel mappings present in
all roots. Production R0 does not rescan a new PGD template or software-walk
every kernel-buffer copy. These construction checks remain available with
`GFLUX_R0_FEATURES=trusted-checks` (also in Rust debug builds). R3's internal
PT ownership/address assertions and empty-directory scans run with
`CONFIG_GFLUX_SELFTEST` or `CONFIG_DEBUG_VM`; App mapping policy is not gated.

Kernel-buffer APIs carry an explicit unsafe lifetime contract: the caller or
registration owner must keep the complete buffer mapped and appropriately
readable/writable through the synchronous operation. Registered exception,
notification and return records use permanent per-CPU storage or the stopped
task's pinned stack. A diagnostic page-table walk is not a lifetime pin.

The following are **not** redundant trusted-construction checks: App PKRU and
gate authentication; user-pointer and executable-byte admission; async return
task/root matching and prevention of privilege upgrades; hardware-valid return
addresses/flags; allocation errors; capability generation and live references;
TLB acknowledgements and RCU retirement; bounds on device and CPU resources.
They remain enforced. MPK-off retains its existing explicit lack of domain
filtering; this trust contract does not turn that mode into App isolation.

## Design and protocols

The [design and roadmap](../design.md) describes the one-VM, one-R3 scope.
Core leasing remains paused. Current protocols, interface numbers and pinned
performance reports are indexed in [docs/README.md](../docs/README.md).
