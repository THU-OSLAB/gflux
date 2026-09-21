# gflux-r3 integration notes

This directory is populated from `~/flux-sosp26-ae/flux/kernel`, not from an
independent Linux or FastLKL tree. `scripts/import-r3.sh` copies the complete
kernel and then copies Flux's `arch/flux` to `arch/gflux`, preserving the gFlux
ABI and entry files already developed here.

The port keeps Flux's Linux subsystems, entry paths, scheduler, signals, fork,
and process semantics. Changes under `arch/gflux` replace host-device ioctls,
hardware UINTR send/return, signal-mediated page faults, and host `mm_struct`
ownership with the explicit gflux-r0 ABI.

No DPDK, SPDK, hostfs, or general host syscall forwarding belongs in the first
prototype.

