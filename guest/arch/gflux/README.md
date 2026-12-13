# gflux guest architecture

The Linux guest targets x86-64. Build with `ARCH=gflux` and select its host
with `GFLUX_HOST=linux` or `GFLUX_HOST=uos`. The product builds use
`linux_full_defconfig` and `uos_defconfig`; `RING2` and `GFLUX_MM` select the
Linux host entry and mm backend on top of the same configuration.

- `host/linux/` builds the guest for the Linux host process; `host/uos/`
  builds the guest for the uos kernel. Each owns its build rules, low-level
  kernel and memory code, and host-specific headers.
- `include/` contains the shared architecture and userspace headers. Builds
  prefer the selected host's headers and use upstream x86 headers where the
  guest needs no override.
- `syscalls/` owns the guest syscall table and header generation.
- `mm/`, `vdso/` and `lib/` contain shared memory, vDSO and string
  library code. The kernel builds assembly offsets from
  `kernel/asm-offsets.c` for the selected host.
- The x86-64 SIMD crypto, CRC, XOR and RAID6 code is upstream `lib/` and
  `arch/x86/crypto/`, built unchanged.
- `scripts/` contains the CPU feature and header installation tools.
