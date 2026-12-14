# host Linux

The `linux` host implementation runs the guest kernel in a Linux host
process on a Linux machine.

| Path | Owns |
| --- | --- |
| `src/main.rs` | `gflux-host-linux` CLI: no configuration parsing, only the boot description its caller prepared |
| `src/lib.rs` | crate root that re-exports the runtime modules |
| `src/{arena,cpu,device,irq,memory,runtime,signal,timer}.rs` | Linux host threads, memory, signals, timers and device control |
| `src/ring.rs` | restricted host file I/O ring |
| `src/signal.rs` | host signal delivery and the manager control descriptor |
| `src/guest/` | guest kernel image admission, exec and bootstrap |
| `kmod/` | the Linux kernel-side interface used by this runtime |

The guest kernel is a statically linked `ET_EXEC` image, `gflux-guest.elf`.
The host maps its load segments privately at the linked addresses, starting
at `0x740000000000`. The ELF entry returns the versioned guest ABI and
function table. The host copies it before guest init memory is reclaimed.
In ABI v10, the boot CPU and secondary CPUs call the same start function.
The guest saves a return frame on each host thread's stack. On shutdown it
restores the stack, callee-saved registers and host TLS before returning.
The host owns both the diagnostics and control descriptors until all
threads join. Rebuild the host, guest and OCI runtime together.
The host executable remains a separate PIE. Build the guest and host
together and use the ELF path for `GFLUX_KERNEL`.

The default Linux guest uses 16 KiB task stacks, a single memory node
with FLATMEM and a maximum buddy order of 9 (2 MiB). SMP does not require
NUMA. Enable CONFIG_NUMA to build a multi-node guest with SPARSEMEM.
IPv4, IPv6, ext4 and OverlayFS are enabled. XFS and Btrfs are disabled.
The guest uses SLUB_TINY and disables guest swap, KSM, memory failure
handling, transparent huge pages and compaction. Explicit 2 MiB hugetlb
pages still work when a contiguous block is available. Fragmentation can
prevent large allocations even with ample free memory. Use CONFIG_COMPACTION
for workloads that need to recover fragmented blocks.

The host process sets sysctl.vm.percpu_pagelist_high_fraction=512 before
the supplied command line. This limits idle per-CPU free lists so the
guest can report free blocks of 64 KiB and larger. Guest command-line
settings can override the fraction. Rebuild the guest and module together
when changing the PTE batch or thread state ABI.

RUN selects an application root by its instance-local ID. The guest can
suggest a logical tag using a read-only device mapping per host thread.
The module owns the hardware root and checks the identity and translation
generation on the current CPU before reusing a tag. Each tag borrows its
root from the instance registry. The module clears matching tags on root
destruction and discards all local tags when the host thread schedules out.

The host sets up one disabled io_uring after filesystem confinement. It
restricts the ring to openat, vectored reads and writes, fsync and fallocate
before enabling it. The syscall filter admits io_uring_enter only on that
descriptor. Guest tasks wait for completions delivered by host events.
Kernels without usable restricted rings retain synchronous file I/O.

Regular-file data on a tmpfs or ramfs export uses direct host calls on
that mount. A nested mount is handled separately. Storage reads first try
RWF_NOWAIT. Buffered storage writes, page writeback and block I/O can pay
extra scheduling costs to keep other guest tasks runnable. Attached disks
still use a blocking blk-mq queue with one request in flight per disk.

Existing build directories keep their kernel configuration. Use a fresh
BUILD_DIR to pick up the new defaults.

The host process confines its own filesystem accesses with Landlock after it
has opened the guest image and the diagnostics file: only the inherited
export trees and the module's device node remain reachable by path.
Set `GFLUX_HOST_FS_UNCONFINED=1` to disable this confinement while debugging.

Build with the root Makefile:

```sh
make build GFLUX_HOST=linux KCONFIG=linux_full_defconfig SMP=1 MAX_CPUS=4
make kmod GFLUX_HOST=linux
```

The host process installs a seccomp allowlist over its host system calls
before entering the guest. Set `GFLUX_HOST_SECCOMP=0` to skip the filter when
debugging a missing host call.
