# Pinned sidecar

vCPU0 (the BSP) is permanently assigned to the gflux-r0 sidecar. It does not
enter ring 3 and is never placed on a scheduler run queue. With host pinning,
the first CPU in `--host-cpus` is therefore reserved for this control plane;
remaining vCPUs execute their bound gflux-r3 contexts.

The initial sidecar configures a periodic local-APIC timer and waits in
`sti; hlt`. KVM boot verifies that a real timer interrupt increments the sidecar
tick counter, covering IDT entry, EOI, and wakeup. The bring-up code has a
bounded TSC timeout so a TCG implementation without a usable LAPIC timer still
reaches the serial smoke-test marker with `timer_ticks=0`. This is the anchor for
simulated Flux timer delivery and future core-allocation mailboxes; neither
mailboxes.

The sidecar owns a fixed-capacity allocator initialized from the actual online
APIC mask. Its core is permanently reserved; worker cores are leased by gflux
instance ID and returned only by an owner-matching lease. The bring-up runtime
assigns every AP to instance 1 and prints the resulting mask. Mailbox transport
and dynamic policy remain future work.
