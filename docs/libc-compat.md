# Ordinary static ELF and libc regression

The default syscall fixture now uses the linker's ordinary static ELF layout
(entry near `0x401000`), rather than a 1-GiB text address. r0's boot payload has
virtual addresses at 196–200 MiB while retaining physical backing at 2–6 MiB.
Each Linux root clears all other low entries except the actual shared Linux
image/RAM ranges; mapping a 4-MiB application cannot replace the boot payload.
Splitting the relocated payload's huge page preserves its physical base, so
the read-only boot-info page does not accidentally map virtual-address-numbered
physical memory.

`scripts/fixtures/linux-libc-init.c` is a separate ordinary libc application.
It uses no r0 gates, custom TLS setup or pre-rewritten syscall instructions.
The same source has been exercised with static musl 1.2.4 and glibc 2.39 builds.
It checks:

- CRT startup arguments and initialized thread-local storage;
- rejection of fixed mappings into shared kernel/probe/MMIO/vmalloc ranges,
  safe hint fallback, and rejection of in-place `mremap` across a boundary;
- 16 pthread create/join rounds with independent TLS, malloc/free and
  contended mutex/condition-variable futex waits;
- 16 signal delivery/return rounds, monotonic clock and nanosleep;
- ramfs open/write/seek/read/stat/close/unlink (not hostfs);
- 16 fork/exec/wait rounds, checking the new environment and fresh TLS;
- formatted stdio, then sleeping PID 1.

The default syscall fixture retains its distinct JIT/COW/NX regression; libc
testing does not replace it. All these tests currently run on one Linux CPU
inside a multi-vCPU r0 VM, not across a Linux SMP scheduler.

## Reproduce

```sh
# Needs musl-tools; no installation is performed by the build script.
./scripts/build-libc-init.sh
GFLUX_INITRAMFS_SOURCE="$PWD/build/libc-rootfs" ./scripts/build-r3-image.sh
GFLUX_R3_ELF="$PWD/build/r3-image/gflux.elf" ./scripts/build-r0.sh
GFLUX_IMAGE="$PWD/build/gflux-with-r3.iso" GFLUX_EXPECT_R3_LIBC=1 \
  GFLUX_ACCEL=kvm GFLUX_CPUS=4 ./scripts/smoke-r0.sh

# Build the same program against the host compiler's static glibc.
GFLUX_LIBC_CC=cc GFLUX_LIBC_ROOTFS="$PWD/build/glibc-rootfs" \
  ./scripts/build-libc-init.sh
GFLUX_INITRAMFS_SOURCE="$PWD/build/glibc-rootfs" ./scripts/build-r3-image.sh
# Rebuild r0's ISO and run the same libc smoke command above.

# Restore the default raw-syscall fixture afterward.
./scripts/build-r3-image.sh
```

`GFLUX_EXPECT_R3_LIBC=1` requires the libc completion marker plus the kernel
fault/bootstrap gates and rejects warnings, panics and fixture failures.
Building a libc ELF or observing only the entry marker is insufficient.

## Randomized heap admission

Repeated glibc exec exposed a real address-admission bug. GDB caught a user
write fault at `0x740e350`, inside the 64–192 MiB shared Linux window;
`gflux_guest_fault_commit` returned `-EINVAL` and Linux delivered SIGBUS.
Generic 64-bit `arch_randomize_brk` could choose this interval. The copied
`arch_prepare_mmap` function is not a hook called by Linux 6.6's generic MM,
and rejecting only the eventual hardware PTE commit was too late. Some shared
kernel data is already writable in this non-MPK configuration.

R0 now publishes its ordered reserved ranges in boot ABI version 2 (112 bytes).
Linux validates and copies the table before boot, adding its zero-page and
legacy runtime guards. `arch_mmap_check` rejects fixed ranges before VMA
admission; `get_unmapped_area` checks the final file-allocator result as well.
The existing brk and in-place mremap limit checks use this path. Downward and
upward stack expansion also check the new interval. Both Linux gap-search
directions skip reserved ranges, and an unusable non-fixed hint falls back.
No extra R0 gate is needed for address selection; R0 independently retains
hardware page-table validation.

Heap randomization retains the generic 1-GiB window, rejecting candidates
whose full instance-RAM-sized headroom overlaps a hole or VMA. This is virtual
placement slack, not an allocation or reservation. Bounded sampling falls
back to Linux's VMA gap search; actual growth is always checked. The kernel
self-test exercises fixed/boundary checks, both gap-search directions, hint
fallback, 256 randomized heap placements and downward stack rejection.
The libc fixture also uses direct `write` diagnostics before formatted stderr.
These regressions are not a guarantee of general glibc compatibility.

## Verification (2026-09-22)

`make check` passed (54 R0 tests, four environment tests and C ABI/exception
tests), as did the separate non-executable Linux compatibility-object build.
Both static libc variants passed KVM with four R0 vCPUs and TCG with two;
glibc additionally passed eight consecutive KVM restarts, each with 16 thread
and 16 fork/exec rounds. The ordinary 4-MiB raw-syscall fixture retained all
seven JIT/COW/signal/NX gates, and the standalone four-vCPU R0 smoke passed.
On `oslab-ar200ca-225h`, the same glibc ISO passed with four KVM vCPUs pinned
one-to-one to host CPUs 0–3. Each libc run also required the kernel admission
and sleeping-fault self-tests. These runs establish correctness regressions,
not performance measurements or Linux SMP coverage.

Remaining work includes dynamic-loader/shared-library cases, broader workloads,
concurrent MM stress on Linux SMP, native MPK scanning/isolation and performance
measurements. Fixed shared ranges at 64–192 MiB, the reserved (now unmapped)
196–200 MiB boot-probe interval, low MMIO and kernel vmalloc remain excluded
from application admission; this is not an
unrestricted Linux address-space implementation.
