# host Linux

The `linux` host implementation runs the guest kernel in a Linux worker
process on a Linux machine.

| Path | Owns |
| --- | --- |
| `src/main.rs` | `gflux-host-linux` CLI: no configuration parsing, only the boot description its caller prepared |
| `src/lib.rs` | crate root that re-exports the runtime modules |
| `src/{arena,cpu,device,memory,protection,runtime,signal,timer,uipi}.rs` | Linux worker threads, memory, signals, timers and device control |
| `src/arch/` | entry and signal assembly, plus x86 executable-rewrite support (removed in a later step) |
| `src/guest/` | guest kernel image admission, exec and bootstrap |
| `kmod/` | the Linux kernel-side interface used by this runtime |

The guest kernel is linked separately as `libgflux-linux.so` and admitted
through the versioned `gflux-abi` contract. Only register transitions and signal
entry use assembly.

Build with the root Makefile:

```sh
make build GFLUX_HOST=linux KCONFIG=native_full_defconfig SMP=1 MAX_CPUS=4 MPK=1
make kmod GFLUX_HOST=linux
```
