# `arch/gflux` contract

The gFlux Linux port starts as a direct copy of Flux `arch/flux`, renamed to
`arch/gflux`; it is not an independently designed runtime. It keeps Flux's
Linux subsystems and architecture paths while replacing host-specific glue with
four narrow mechanisms:

1. synchronous `syscall`/hypercall-style calls into gflux-r0 for privileged
   address-space lifecycle operations;
2. a shared per-vCPU control page for pending notifications and fast state;
3. page-fault delegation that returns only after the fault is fixed or
   classified as an application-visible fault; and
4. validated page-table-page sharing, with ownership and TLB-generation checks
   enforced by gflux-r0.

No DPDK, SPDK, hostfs, or general host syscall forwarding belongs in the first
prototype.

`include/asm/notify.h` is the first executable ring-3 contract. It implements
the enable/disable half of software-UINTR using the same SC rendezvous as r0;
`tests/notify_abi.c` stress-tests concurrent producer/enabler races.

`kernel/x86/gflux_entry.S` consumes the Flux-compatible synthetic tail and
coexists with Flux's original `kernel/x86/entry.S`. It builds the same 160-byte
GPR/orig_ax/UIRRV frame and replaces UIRET with the r0 fast-return gate.
`include/asm/gflux_entry.h` locks down every externally relevant offset without
replacing Flux's full `include/asm/ptrace.h`.
