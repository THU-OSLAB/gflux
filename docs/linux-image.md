# Linux executable and r0 loader

`make build-r3-image` builds the actual copied Linux kernel with
`CONFIG_GFLUX_EXECUTABLE=y` and emits `build/r3-image/gflux.elf`. The entry is
`gflux_start_kernel`, not the freestanding smoke payload. The existing Linux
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
blob in 6–40 MiB, and at least 128 MiB of low RAM. General memory-map allocation
and per-instance address spaces will replace these reserved arenas.

**Loading is not Linux execution.** The loader currently reports the entry and
leaves the workers in the verified r0 test payload. It does not jump into
`gflux_start_kernel` with uninitialized arguments: that function still expects
a runtime operation table, initial GS/stack, memory pool and CPU startup data.
The next boot phase must install those guest-backed operations, replace the
remaining host-device/MM calls, and provide notification/exception entry and
return. Worker activation must establish its Linux GS, stack and selected
address space before handoff. No Linux boot-complete claim follows from this
load test.
