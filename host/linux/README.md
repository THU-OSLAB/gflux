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
In ABI v11, the boot CPU and secondary CPUs call the same start function.
The guest saves a return frame on each host thread's stack. On shutdown it
restores the stack, callee-saved registers and host TLS before returning.
The host opens the control device and registers the RAM window before
starting the guest. The guest borrows the device fd. With filtering enabled
the descriptor stays reserved until process exit. Rebuild the host, guest,
kernel module and OCI runtime together.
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
descriptor, with one submission, no waits and no flags. The filter denies
close and fcntl on the device and ring descriptors until process exit.
Guest tasks wait for completions delivered by host events.
Kernels without usable restricted rings retain synchronous file I/O.

Regular-file data on a tmpfs or ramfs export uses direct host calls on
that mount. A nested mount is handled separately. Storage reads first try
RWF_NOWAIT. Buffered storage writes, page writeback and block I/O can pay
extra scheduling costs to keep other guest tasks runnable. Attached disks
still use a blocking blk-mq queue with one request in flight per disk.

Existing build directories keep their kernel configuration. Use a fresh
BUILD_DIR to pick up the new defaults.

The default Linux guest enables cgroup BPF for OCI device policies. It
disables unprivileged BPF by default and keeps loadable modules disabled.
This does not authorize bpf on the host. A guest with sufficient privileges
can still use its own bpf syscall.

The host drops capabilities before creating the I/O ring and host threads.
It retains a subset for hostfs and, only with explicit packet networking,
CAP_NET_RAW. The host drops CAP_MKNOD and denies creating character and
block device nodes in exports. Device nodes must live in guest storage.
Guest port I/O calls return ENOSYS. Guest file capabilities
cannot be set on hostfs exports. Landlock grants paths in the export trees
and no longer grants a separate path to the control device. Landlock ABI 5
or later also restricts device ioctls on files opened after confinement.
Set `GFLUX_HOST_FS_UNCONFINED=1` only for debugging filesystem confinement.

The Linux boot field `packet_network` defaults to false. The manager enables
it for a sandbox network namespace or an explicitly selected static
interface. Treat it as raw packet access in the entire launch namespace.
Only grant it in a dedicated namespace or a dedicated VM. An interface name
selects a transport and does not restrict the guest to that interface.

Build with the root Makefile:

```sh
make build GFLUX_HOST=linux KCONFIG=linux_full_defconfig SMP=1 MAX_CPUS=4
make kmod GFLUX_HOST=linux
```

The host process installs a seccomp allowlist over its host system calls
before entering the guest. Set `GFLUX_HOST_SECCOMP=0` to skip the filter when
debugging a missing host call.
