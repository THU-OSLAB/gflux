# Flux source provenance

Imported from `oslab-ar200ca-225h:~/flux-sosp26-ae/flux`, whose canonical path
is `/mnt/u/tiankaifu/flux-sosp26-ae/flux`, on 2026-09-22 (Asia/Shanghai).

- Source commit: `8ffa052e4a2cd43070078d98e49169432714ef35`
- Source `kernel/` tree: `10f582596c9d905bf2cc00c164772d6d0ed784f7`
- Source `include/` tree: `5ee45064c3d98762b28e811731f04ecd92c0c40a`

The source kernel worktree was clean. Both trees were transferred using
`git archive` of that exact commit. The Linux tree, including its license
files, is copied here. The source `arch/flux` is retained only as `arch/gflux`,
which began as a direct copy plus the previously implemented gFlux ABI/entry
overlay. The duplicate `arch/flux` directory was removed after import; the
original is recoverable from the import commit or the source repository.
The outer public ABI headers were initially copied into `host-abi/include`
for the host-backend transition. That unused runtime/kmod header copy and its
global include path have since been removed: the native port uses only
`arch/gflux/include/uapi/gflux/`. The original headers remain recoverable from
the import commit or the source repository; future imports do not copy them.

This is an import baseline, not itself evidence that Linux boots under backends/monitor.
At import, the inherited host runtime calls, UINTR instructions, and signal
bridge required replacement in `arch/gflux`; subsequent commits record that work.
The original Flux repository has not been modified.

## Unified host-backend import

On 2026-11-05, the host runtime and `arch/flux` from Flux commit
`c1b54bb55` were integrated into the single `arch/gflux` architecture. Host services live
in `arch/gflux/backends/linux`, and ISA implementations live in
`arch/gflux/arch/{x86,riscv}`. Every backend builds with `ARCH=gflux` and
`CONFIG_GFLUX_*`; there is no second `arch/flux` port.
The removal of `arch/flux` and host ABI headers described above records the
earlier guest-only import; the unified repository now maintains these as the
active x86/RV64 host port and its runtime/module ABI.

There is still one Linux source tree. The 35 differing generic base files and
the ordered host compatibility patches live in `../patches/6.6/linux/` and
are applied only during host-port builds. Guest builds retain the source
restorations below and their existing patch profile. Both profiles use the
same transaction engine and source lock. See [backend contracts](../BACKENDS.md)
and the full import hashes in `../patches/6.6/linux/provenance.json`.

## Generic-source restorations

Twenty-three files now exactly match the upstream Linux `v6.6` tag:

- `fs/proc/base.c` and `fs/proc/task_nommu.c`: retired NOMMU host-smaps proxy.
- `init/main.c`: boot stdio uses ordinary `/dev/console`, with HVC console
  discovery entirely in `arch/gflux` and the device node in the initramfs.
- `mm/mm_init.c`: physical RAM no longer starts at a host virtual address.
- `mm/page_alloc.c`, `include/linux/gfp_types.h`, and
  `include/trace/events/mmflags.h`: retired elastic/UBUF allocator integration
  and NOMMU-only changes; the native backend always uses the MMU allocator.
- `fs/eventpoll.c`: retired disabled fast-net polling hook.
- `fs/buffer.c` and `mm/percpu.c`: restore the IRQ-enabled and per-CPU
  template alignment assertions; native entry and layout must satisfy them.
- `include/linux/thread_info.h`: restore zeroed, memory-accounted task stacks.
- `include/linux/fs.h` and `include/linux/mm_types.h`: remove unreferenced
  UBUF and host-page-table fields.
- `fs/xfs/xfs_buf.c`: remove the inherited NOMMU allocation/mapping branches.
- `fs/ext4/page-io.c`, `fs/read_write.c`, `mm/filemap.c`, and `init/calibrate.c`:
  restore upstream diagnostics, comments and whitespace.
- `include/asm-generic/atomic64.h` and `include/asm-generic/pgalloc.h`: retire
  overrides not used by gFlux's native atomic and page-table allocators.
- `crypto/xor.c`, `kernel/cpu.c`, and `include/linux/cpu.h`: retire the
  cooperative IRQ-yield API. Its RAID6 caller and cpu_relax-only arch wrapper
  are also removed; RAID6's separate architecture-selection deltas remain.

The repository-level `patches/6.6/monitor/restored.sha256` is checked by both
`make check` and the R3 build script. The latter also checks that the required
patches in `patches/6.6/monitor/series` are applied: virtio DMA and the opt-in
cache-local scheduler wake policy. The scheduler default is unchanged for
other architectures; gFlux opts out of same-LLC wake-list offload only.
This is a named-file audit, not a claim that all
inherited generic-source differences have been eliminated. In particular,
native fork/rewrite and VMA lifecycle integration still require further review.
