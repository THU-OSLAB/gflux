# Linux executable and r0 loader

`make build-r3-image` builds the actual copied Linux kernel with
`CONFIG_GFLUX_EXECUTABLE=y` and emits `build/r3-image/gflux.elf`. The entry is
`gflux_guest_entry`, not the freestanding smoke payload. The existing Linux
6.6 compatibility configuration, including SMP and MMU, is retained. The normal
`build-r3` target still emits the relocatable object used during porting.

The executable linker layout starts at 64 MiB, separates RX text, read-only
data, and RW data into distinct page-aligned load segments, and gives the
per-CPU template a zero VMA with a nonzero physical load address. This matches
the Linux GS-offset model: the initial GS bias must point to the loaded
template. It does not grant CPL3 access to virtual address zero.

The Rust ELF validator is shared by r0 and `gflux-env inspect-r3 ELF_PATH`.
Before copying any destination segment it checks ELF class/machine/type,
program-header bounds, file and memory overflow, arena bounds, page alignment,
overlapping page footprints, W+X permissions, dynamic-loader dependencies and
an executable entry. Only identity-mapped segments and the non-executable
zero-VMA per-CPU template are accepted by this initial platform layout.

To include the ELF as a Multiboot module and verify loading:

```sh
make build-r3-image
GFLUX_R3_ELF="$PWD/build/r3-image/gflux.elf" make build-r0
GFLUX_IMAGE="$PWD/build/gflux-with-r3.iso" GFLUX_EXPECT_R3_LOAD=1 \
  GFLUX_ACCEL=tcg GFLUX_CPUS=2 ./scripts/smoke-r0.sh
```

r0 revokes user access to the module window after its existing fault/notification
probes and reads the module through its supervisor-only NX direct map. The old
0–2 MiB bootstrap identity mapping has already been removed; r0 runs at a high
VMA with physical CR3/PTE addresses (see `virtual-layout.md`). It uses reserved
page-table frames at 40–42 MiB,
loads segments into 64–128 MiB, clears BSS and page padding, and installs user
page permissions from the validated load flags. The high r0 mapping stays
supervisor-only. It verifies copied bytes, BSS and installed leaf entries.
Before reusing image frames, it revokes the entire probe alias window and
waits for TLB acknowledgements from every online AP, preventing stale writable
aliases to the new Linux text. Final mappings are also flushed on all CPUs.
The QEMU/GRUB bring-up contract requires module metadata below 1 MiB, the module
blob in 6–40 MiB, and at least 192 MiB of low RAM. General memory-map allocation
and per-instance address spaces will replace these reserved arenas.

## Guest bootstrap

After the loader probes, r0 hands the first leased worker a read-only, versioned
112-byte version-2 `gflux_boot_info`, including R0's reserved virtual ranges.
The assembly entry initializes GS through the checked R0 service, the initial
per-CPU offset and the Linux stack, then calls the original `gflux_start_kernel`
through a guest-backed operation table. r0 supplies 64 MiB of zeroed RAM at
128–192 MiB. XSAVE/FSGSBASE are enabled before entry, but XCR0 excludes PKRU;
R0 saves/restores PKRU explicitly. See `guest-mpk.md` for this invariant and
the remaining MPK prerequisites. TSC frequency comes from
CPUID or a bounded PIT channel-2 calibration. This boot does not require UINTR.
Monotonic time uses that guest TSC source. Persistent wall-clock initialization
still has an inherited host `clock_gettime` attempt that fails and falls back
to zero in executable mode; a native wall-clock source remains to be supplied.

The current handoff admits **one Linux CPU**. r0 still boots multiple pinned
workers, but other workers remain in the r0 probe payload; building Linux with
SMP is not evidence of Linux SMP execution.

Linux printk reaches the r0 serial driver through a checked service gate.
Boot stdout/stderr use the same gate through Linux file operations; stdin is
EOF until a serial receive queue is implemented. No host stdio poll thread is
created in executable mode.
Dynamic per-CPU setup re-registers the software notification state and landing
stack. Timer notifications enter the actual Linux IRQ handler and return through
the r0 synthetic-frame gate. The sidecar polls at 10 microsecond intervals and
retries unclaimed timers after 1 millisecond, using Flux iokd's atomic
deadline/pending-claim protocol. A delayed delivery cannot clear a newly armed
deadline. These are prototype polling parameters, not measured latency claims.

Kernel vmalloc aliases map leased RAM through r0, with range/permission checks
and no writable-executable leaf. A failed mapping batch may retain its earlier
pages. Unmap waits for TLB acknowledgements before Linux can recycle backing
pages; kernel-template page-table frames remain reserved. Shootdowns now use
a coordinator and cooperative private-mailbox polling by waiting CLI services.
The multicore CLI-wait probe exercises this protocol, not a full Linux SMP boot.
Application roots have a separate recyclable table arena at 42–64 MiB; see
`address-spaces.md` for their ownership, validation and current layout limits.

Executable mode excludes the old host `/init` binfmt and OCI status ring. The
build embeds a small **real ELF** `/init`, or accepts `GFLUX_INITRAMFS_SOURCE`
using Linux's initramfs-source format. Linux follows its normal ELF exec path.
The supplied fixture uses ordinary Linux syscalls; its presence or loading does
not prove that rewriting, application entry or application isolation works.
It is linked at the ordinary low static ELF address. Optional static musl/glibc
tests and `GFLUX_EXPECT_R3_LIBC=1` are described in `libc-compat.md`.

To test kernel initialization separately from application execution:

```sh
GFLUX_IMAGE="$PWD/build/gflux-with-r3.iso" GFLUX_EXPECT_R3_BOOTSTRAP=1 \
  GFLUX_ACCEL=kvm GFLUX_CPUS=2 ./scripts/smoke-r0.sh
# Additionally require real sleeping Linux PF/context tests, without warnings.
GFLUX_IMAGE="$PWD/build/gflux-with-r3.iso" GFLUX_EXPECT_R3_FAULT=1 \
  GFLUX_ACCEL=kvm GFLUX_CPUS=4 ./scripts/smoke-r0.sh
# Requires output from the ELF application and rejects application failures.
GFLUX_IMAGE="$PWD/build/gflux-with-r3.iso" GFLUX_EXPECT_R3_APP=1 \
  GFLUX_ACCEL=kvm GFLUX_CPUS=2 ./scripts/smoke-r0.sh
# Default-fixture user faults, signals, JIT restoration and fork/COW.
GFLUX_IMAGE="$PWD/build/gflux-with-r3.iso" GFLUX_EXPECT_R3_REGRESSION=1 \
  GFLUX_ACCEL=kvm GFLUX_CPUS=4 ./scripts/smoke-r0.sh
```

The bootstrap gate checks Linux entry, real timer acknowledgement and the
`/init` execution attempt. It explicitly permits a later exec failure; it is not
a boot-complete test. Native guest mm creation, projection, invalidation and
CR3 switching now let the non-MPK ELF execute through the guest rewriter and
Linux-backed runtime pages. The stronger regression gate checks application
behavior, not just entry; see `guest-rewrite.md`. MPK application rewriting
still deliberately fails with `-EOPNOTSUPP`. Other unported
host operations still fail with `-ENOSYS`, rather than forwarding syscalls.
Linux direct exceptions now use registered, task-owned contexts and checked
resume gates; the sleeping-kthread fault test is described in
`direct-exceptions.md`. General ELF/libc compatibility, MPK scanning and
application isolation, full Linux SMP and instance teardown
remain incomplete. On panic r0 cancels timer delivery, drops the worker's active
mm reference, removes it from future TLB targets and parks it. Its lease,
address-space objects and memory are not yet reclaimed by instance teardown.
