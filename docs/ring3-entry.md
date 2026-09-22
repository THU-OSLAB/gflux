# Ring-3 notification entry

Each application processor has a private GDT, 64-bit TSS, ring-0 stack, and
ring-3 stack. The TSS I/O bitmap starts beyond the TSS limit, so CPL3 has no I/O
port access. During boot probes, only the relocated 196–198 MiB RX text and
198–200 MiB RW/NX data windows have the page-table U/S bit (physical 2–6 MiB);
the r0 image, IDT, GDTs, TSSs,
return slots, and AP stacks are supervisor-only.

The private-slot protocol below describes the boot probe. Actual Linux uses
task-owned exception/notification contexts and the checked context-resume ABI
described in `direct-exceptions.md`, without retaining those r0 return slots.

The external interrupt path saves all GPRs before calling Rust. For a CPL3
interruption, r0 records the five hardware-return words in an atomic per-vCPU
slot and redirects the frame to the registered handler. A second entry is
rejected while the slot is active. The CPL3 handler cannot choose its resumed
RIP/RSP/CS/SS: the DPL3 fast-return gate restores them from the r0-owned slot.

Before redirecting, r0 writes the Flux-compatible UINTR tail at the top of the
registered handler stack: UIRRV, original RIP, RFLAGS, and RSP. Handler RSP
points at UIRRV. The first word is Flux vector metadata; the remaining three
match the hardware frame consumed by UIRET.

Ring 3 registers its notification handler, fault handler, and per-vCPU handler
stack through a DPL3 gate before accepting work. r0 checks both instruction
pointers against the linker-defined user-text interval, requires the exact
assigned aligned stack top, and atomically publishes the registration. Interrupt
and fault entry use only this r0-owned copy.

This is a bring-up equivalent of UINTR, not yet the final Flux ABI. The tail
layout now matches Flux, but `arch/gflux` must replace the Intel-only UIRET with
the r0 fast-return gate and integrate Flux's full register-save entry.
Registration must also be generalized from the static payload to a gflux-r3
image capability.
