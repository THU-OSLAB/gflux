# L1 Linux runtime

This crate owns the L1 Linux worker threads, mappings, signals and runtime
resources. It depends on `gflux-abi`; it does not depend on the manager or
on uos implementation code. OCI input/lifecycle belong to `manager/`,
and workload initialization/exec belong to `init/`.

The executable is built by Cargo. The LibOS is linked separately as
`libgflux-linux.so` and admitted through the versioned `gflux-abi` interface.
Only register transitions and signal entry use architecture assembly.

`gflux-l1-linux run --config BOOT_JSON` consumes the manager's typed boot
resources. It does not parse OCI or apply container policy. The common Rust
`gflux-init` applies that policy after the backend enters Linux.

Build through the root Makefile with `GFLUX_L1=linux`. The kernel-module
interface is the only host module and needs no separate selection.
