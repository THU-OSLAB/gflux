# Linux execution backend

This independent Rust crate owns the host CPU, mapping, signal and backend
resource lifetimes. It depends on `gflux-abi`; it does not depend on manager
or monitor implementation code. OCI input/lifecycle belong to `flux/env/`,
and workload initialization/exec belong to `flux/init/`.

The executable is built by Cargo. The LibOS is linked separately as
`libgflux-linux.so` and admitted through the versioned `gflux-abi` interface.
Only register transitions and signal entry use architecture assembly.

`gflux-backend-linux run --config BOOT_JSON` consumes the manager's typed boot
resources. It does not parse OCI or apply container policy. The common Rust
`gflux-init` applies that policy after the backend enters Linux.

Build through the root Makefile with `GFLUX_BACKEND=linux`,
`GFLUX_ARCH=x86|riscv`, and `GFLUX_MM=kmod|umm`. Native x86 requires UINTR;
use the monitor backend on x86 hosts without UINTR. FNET/SPDK services are
currently unavailable in the Rust backend and are rejected at configuration.
