# Ring0 x2APIC baseline

Historical experiment, retired after commit `017178fdd`. The raw feature,
dedicated IDT vector and runner mode are no longer part of the current tree.
The measured results remain in `ipi-schbench-results.md`; the original code
can be recovered from that commit. Use `ipi.md` for the single supported R0
IPI benchmark. The following describes the retired measurement boundary.

Before the ordinary boot tests, two APs stay in ring0. The sender directly
writes x2APIC ICR with production MFENCE/LFENCE publication ordering. The
receiver's dedicated vector saves only three GPRs, timestamps, EOIs, timestamps
again, restores registers and IRETQs. No syscall, common dispatcher, SWAPGS,
PKRU, FPU, R3 delegation, Linux handler or timer is involved. One IPI is sent
per handshake, without retries. The receiver publishes completion after
returning to its polling loop; the next send waits for that publication.

64 warmups and 1024 samples are reported in invariant **TSC ticks**, not actual
core-clock cycles. `send-to-entry` includes stamp/register preparation, the
publication fences, ICR write, delivery, architectural interrupt entry, three
pushes and the entry stamp. It is an upper bound on propagation, not a pure
hardware timing. `eoi-stamp-to-resume` includes the assembly epilogue, IRETQ,
poll-loop detection and its timestamp. Separate per-stage medians do not add.
Cross-CPU TSC order is checked; that does not substitute for calibrating small
clock offsets. Report any traced exits separately from untraced timings.
