# gflux guest architecture

The Linux guest targets x86-64. Build with `ARCH=gflux` and select its host
with `GFLUX_HOST=linux` or `GFLUX_HOST=uos`. The matching defaults are
`linux_defconfig` and `uos_defconfig`; `linux_full_defconfig` and
`uos_memory_intensive_defconfig` provide larger configurations.

- `host/linux/` builds the guest for the Linux host process; `host/uos/`
  builds the guest for the uos kernel. Each owns its build rules, low-level
  kernel and memory code, and host-specific headers.
- `include/` contains the shared architecture and userspace headers. Builds
  prefer the selected host's headers and use upstream x86 headers where the
  guest needs no override.
- `syscalls/` owns the guest syscall table and header generation.
- `mm/`, `vdso/`, `crypto/`, and `lib/` contain shared memory, vDSO,
  cryptographic, and library code. The kernel builds assembly offsets from
  `kernel/asm-offsets.c` for the selected host.
- `scripts/` contains the CPU feature and header installation tools.
