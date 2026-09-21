# gflux-r3 notification entry

The gflux architecture keeps Flux's existing register image. r0 enters
`gflux_notification_entry` with RSP pointing at the synthetic UIRRV word. The
entry reserves `orig_ax`, pushes all 15 GPRs in Flux order, and passes a
160-byte `gflux_r3_regs` frame to `gflux_notification_dispatch`. The new file is
named `gflux_entry.S`; Flux's original `kernel/x86/entry.S` remains intact.

The return function restores every GPR, skips only `orig_ax`, and leaves RSP at
UIRRV. Instead of the Intel-only UIRET instruction it executes the validated
gFlux return gate; r0 restores RIP/RFLAGS/RSP/CS/SS from its private slot. C
compile-time assertions protect all offsets, and the standalone assembly object
is built by `make check` before the full Linux source is imported. The same
assembly source is also linked into the r0 ring-3 payload; smoke tests execute
the complete save/dispatch/restore/fast-gate path rather than a return stub.
