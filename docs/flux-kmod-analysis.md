# Flux host-module decomposition

The reference module currently contains about 8 KLOC of C and three distinct
classes of responsibility. gFlux should preserve the required semantics, not
the Linux-host implementation.

## Replace with direct guest-r0 mechanisms

- `uintr.c`: xsave state switching, scheduler/signal hooks, posted-bit folding,
  and synthetic signal repair become guest interrupt entry/return plus the
  software-UINTR shared state.
- `mm/core.c`: copy/switch/release of host `mm_struct` becomes r0-owned address
  space objects and CR3/PCID activation.
- `mm/projection.c`: host page-fault interception and SIGSEGV projection becomes
  direct #PF delegation to gflux-r3.
- `mpk.c`: signal-frame PKRU patching becomes r0 validation of all r3 return
  frames and explicit PKRU policy on privilege transitions.

## Redesign around shared page-table ownership

- `mm/alias.c`, `reservation.c`, and `fork.c` currently coordinate host VMAs,
  GUP pins, aliases, fork gates, and cached host address spaces. gFlux instead
  gives r3 writable mappings of selected page-table pages while r0 retains
  ownership metadata and validates commits. Copy-on-write leaf changes can be
  local; allocation, reclamation, page-table topology, and TLB shootdown remain
  r0 operations.
- `mm/maps.c`, `context.c`, and `elastic.c` become explicit address-space object
  metadata rather than host file/ioctl state.

## Eliminate entirely from the privileged path

- ftrace hooks, tracepoint hooks, `/dev/flux*`, host `SIGSEGV`/`SIGBUS` frames,
  host task scheduler coupling, and kprobe/kallsyms compatibility;
- DPDK, SPDK, hostfs, and OCI lifecycle in the initial r0 prototype.

## Decoupling address spaces from pinned threads

A pinned vCPU owns execution state, not an address space. Address spaces are
stable r0 objects (`asid`, root page, PCID generation, owner guest, active-vCPU
mask). A vCPU activates an object by handle. Fork clones the object independently
of any vCPU; scheduling only changes the active handle. This removes the current
implicit association between host thread `current->mm` and Flux CPU placement.

