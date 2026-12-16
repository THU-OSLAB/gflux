# gflux guest architecture

The x86-64 Linux guest runs inside the host process. The top-level Makefile
uses `ARCH=gflux` and `configs/defconfig`.

- `kernel/` handles boot, system calls, application entry and exit, interrupts and time.
- `mm/` manages guest memory and publishes mappings to the host module.
- `include/` provides architecture and userspace headers ahead of the x86 defaults.
- `blk/`, `net/` and `fs/` connect guest devices and filesystems to host resources.
- `syscalls/` generates the syscall table and headers.
- `vdso/`, `lib/` and `scripts/` provide the vDSO, string routines and build tools.
