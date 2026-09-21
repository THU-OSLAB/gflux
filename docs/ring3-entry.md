# Ring-3 notification entry

Each application processor has a private GDT, 64-bit TSS, ring-0 stack, and
ring-3 stack. The TSS I/O bitmap starts beyond the TSS limit, so CPL3 has no I/O
port access. Only the dedicated 2-4 MiB user-text huge page and 4-6 MiB
user-stack huge page have the page-table U/S bit; the r0 image, IDT, GDTs, TSSs,
return slots, and AP stacks are supervisor-only.

The external interrupt path saves all GPRs before calling Rust. For a CPL3
interruption, r0 records the five hardware-return words in an atomic per-vCPU
slot and redirects the frame to the registered handler. A second entry is
rejected while the slot is active. The CPL3 handler cannot choose its resumed
RIP/RSP/CS/SS: the DPL3 fast-return gate restores them from the r0-owned slot.

This is a bring-up equivalent of UINTR, not yet the final Flux ABI. Remaining
work is to register and validate a gflux-r3 handler/stack, reproduce the exact
tail frame consumed by Flux's assembly handler, enforce canonical/user address
ranges, and replace the temporary `int 0xf2` gate with the selected syscall or
call-gate fast path.

