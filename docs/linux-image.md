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

r0 restores a supervisor-only identity view of the module after its existing
fault/notification probes. It uses reserved page-table frames at 40–42 MiB,
loads segments into 64–128 MiB, clears BSS and page padding, and installs user
page permissions from the validated load flags. The original r0 mapping stays
supervisor-only. It verifies copied bytes, BSS and installed leaf entries.
Before reusing image frames, it revokes the entire probe alias window and
waits for TLB acknowledgements from every online AP, preventing stale writable
aliases to the new Linux text. Final mappings are also flushed on all CPUs.
The QEMU/GRUB bring-up contract requires module metadata below 1 MiB, the module
blob in 6–40 MiB, and at least 192 MiB of low RAM. General memory-map allocation
and per-instance address spaces will replace these reserved arenas.

## Guest bootstrap

After the loader probes, r0 hands the first leased worker a read-only, versioned
40-byte `gflux_boot_info`. The assembly entry initializes GS, the initial
per-CPU offset and the Linux stack, then calls the original `gflux_start_kernel`
through a guest-backed operation table. r0 supplies 64 MiB of zeroed RAM at
128–192 MiB. XSAVE/FSGSBASE are enabled before entry; TSC frequency comes from
CPUID or a bounded PIT channel-2 calibration. This boot does not require UINTR.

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
pages; page-table frames remain reserved. This synchronous bootstrap shootdown
must be replaced with the address-space generation/coordinator path before
enabling multiple Linux CPUs.

Executable mode excludes the old host `/init` binfmt and OCI status ring. The
build embeds a small **real ELF** `/init`, or accepts `GFLUX_INITRAMFS_SOURCE`
using Linux's initramfs-source format. Linux follows its normal ELF exec path.
The supplied fixture uses ordinary Linux syscalls; its presence or loading does
not prove that rewriting, application entry or application isolation works.

To test kernel initialization separately from application execution:

```sh
GFLUX_IMAGE="$PWD/build/gflux-with-r3.iso" GFLUX_EXPECT_R3_BOOTSTRAP=1 \
  GFLUX_ACCEL=kvm GFLUX_CPUS=2 ./scripts/smoke-r0.sh
# Stricter, not yet expected to pass: requires output from the ELF application.
GFLUX_IMAGE="$PWD/build/gflux-with-r3.iso" GFLUX_EXPECT_R3_APP=1 \
  GFLUX_ACCEL=kvm GFLUX_CPUS=2 ./scripts/smoke-r0.sh
```

The bootstrap gate checks Linux entry, real timer acknowledgement and the
`/init` execution attempt. It explicitly permits a later exec failure; it is not
a boot-complete test. Host operations still needed by the application MM/exec
path fail with `-ENOSYS`, rather than issuing host syscalls from the guest.
The current real-init failure is `GFLUX_DEV_IO_ALIAS_PAGES` followed by
`GFLUX_DEV_IO_RESERVE_ALIAS_RANGE`; the latter aborts ELF loading with `-ENOSYS`.
General executable rewriting, application address spaces, Linux fault-handler
registration, application MPK return, full Linux SMP and instance teardown
remain incomplete. On panic r0 cancels timer delivery and parks the worker;
it does not reclaim that worker's lease or memory.
