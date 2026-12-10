# host Linux

The `linux` host implementation runs the guest kernel in a Linux host
process on a Linux machine.

| Path | Owns |
| --- | --- |
| `src/main.rs` | `gflux-host-linux` CLI: no configuration parsing, only the boot description its caller prepared |
| `src/lib.rs` | crate root that re-exports the runtime modules |
| `src/{arena,cpu,device,irq,memory,runtime,signal,timer}.rs` | Linux host threads, memory, signals, timers and device control |
| `src/arch/` | entry and signal assembly |
| `src/guest/` | guest kernel image admission, exec and bootstrap |
| `kmod/` | the Linux kernel-side interface used by this runtime |

The guest kernel is linked separately as `libgflux-linux.so` and admitted
through the versioned `gflux-abi` contract. Only register transitions and signal
entry use assembly.

The host process confines its own filesystem accesses with Landlock after it
has opened the guest image, the control devices and the diagnostics file:
only the inherited export trees and `/dev/gflux*` remain reachable by path.
Set `GFLUX_HOST_FS_UNCONFINED=1` to disable this confinement while debugging.

Build with the root Makefile:

```sh
make build GFLUX_HOST=linux KCONFIG=linux_full_defconfig SMP=1 MAX_CPUS=4
make kmod GFLUX_HOST=linux
```

The host process installs a seccomp allowlist over its host system calls
before entering the guest. Set `GFLUX_HOST_SECCOMP=0` to skip the filter when
debugging a missing host call.
