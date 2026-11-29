# L1 Linux

The `linux` L1 implementation runs L2 as a Linux LibOS process on a Linux host.

| Path | Owns |
| --- | --- |
| `src/main.rs` | `gflux-l1-linux` CLI: no configuration parsing, only the boot description its caller prepared |
| `src/lib.rs` | crate root that re-exports the runtime modules |
| `src/host/` | Linux worker threads, memory, signals, timers, device control and the entry assembly |
| `src/libos/` | in-process LibOS services: kernel image admission, exec and bootstrap |
| `src/arch/` | x86 executable-rewrite support (removed in a later step) |
| `kmod/` | the Linux kernel-side interface used by this runtime |

The L2 image is linked separately as `libgflux-linux.so` and admitted through
the versioned `gflux-abi` contract. Only register transitions and signal entry
use assembly.

Build with the root Makefile:

```sh
make build GFLUX_L1=linux KCONFIG=native_full_defconfig SMP=1 MAX_CPUS=4 MPK=1
make kmod GFLUX_L1=linux
```
