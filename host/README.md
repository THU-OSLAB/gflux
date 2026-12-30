# Linux host

`gflux-host-linux` runs one guest kernel per host process. Each host thread
runs a guest CPU. The [kernel module](kmod/README.md) owns application page
tables and the switcher. See [build and run](../README.md#build-and-run)
for prerequisites and commands.

| Code | Responsibility |
| --- | --- |
| [main.rs](src/main.rs) and [runtime.rs](src/runtime.rs) | Describe the guest image and run a prepared boot configuration |
| [guest/](src/guest/) | Load the guest ELF and prepare the bootstrap environment |
| [cpu.rs](src/cpu.rs) and [signal.rs](src/signal.rs) | CPU placement and signal handling |
| [memory.rs](src/memory.rs) and [ram.rs](src/ram.rs) | Guest memory and RAM backing |
| [confine.rs](src/confine.rs), [seccomp.rs](src/seccomp.rs) and [ring.rs](src/ring.rs) | Filesystem access, syscall filtering and restricted I/O |

## Boot and memory

The guest kernel is a statically linked `ET_EXEC` image, `gflux-guest.elf`.
The host maps its load segments privately at the linked addresses, starting
at `0x740000000000`. The ELF entry returns the versioned guest ABI and
function table. The host copies it before guest init memory is reclaimed.
In ABI v11, the boot CPU and secondary CPUs call the same start function.
The guest saves a return frame on each host thread's stack. On shutdown it
restores the stack, callee-saved registers and host TLS before returning.
The host opens the control device and registers the RAM window before
starting the guest. The guest borrows the device FD. The host executable
remains a separate PIE.
Rebuild the host, guest, module, manager and init together after an ABI change.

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
settings can override the fraction.

RUN selects an application root by its instance-local ID. The guest can
suggest a logical tag using a read-only device mapping per host thread.
The module owns the hardware root and checks the identity and translation
generation on the current CPU before reusing a tag. Each tag borrows its
root from the instance registry. The module clears matching tags on root
destruction and discards all local tags when the host thread schedules out.

## File I/O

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

## Confinement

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
and excludes the control device. Landlock ABI 5
or later also restricts device ioctls on files opened after confinement.
Set `GFLUX_HOST_FS_UNCONFINED=1` only for debugging filesystem confinement.

The Linux boot field `packet_network` defaults to false. The manager enables
it for a sandbox network namespace or an explicitly selected static
interface. Treat it as raw packet access in the entire launch namespace.
Only grant it in a dedicated namespace or a dedicated VM. An interface name
selects a transport and does not restrict the guest to that interface.

`GFLUX_HOST_SECCOMP=0` disables the host syscall filter for debugging.
