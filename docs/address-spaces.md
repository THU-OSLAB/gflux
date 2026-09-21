# Address spaces and pinned vCPUs

gflux-r0 treats a pinned vCPU as execution state, not as the owner of an
address space. An address space is an independent r0 object identified by a
`(slot, generation)` handle and containing an owner, an authorized root frame,
and an active-vCPU bitmap. A scheduler switch activates a handle and receives
the corresponding CR3 frame; fork creates a new handle and root without
creating or rebinding a host thread.

Each slot uses a short r0 spin lock to serialize lifecycle changes with
activation. A live address space cannot be destroyed while any vCPU bit is set.
The generation changes whenever a slot is reused, so a stale gflux-r3 handle
cannot activate or destroy a later tenant's address space. Ring 3 never supplies
an unchecked CR3 value at switch time.

The current implementation is a fixed-capacity metadata table with unit tests
for multi-vCPU activation, active-object destruction, stale handle reuse, fork
identity, root alignment, and vCPU bounds. The boot self-test copies a second
PML4 root, creates two generation-tagged objects, activates the alternate root
with a real CR3 write, verifies it, and
returns to the original root. PCID is enabled only when advertised; INVPCID
invalidates the alternate context when available. Production frame allocation
and general page-table construction remain.

Every page-table mutation advances an r0-owned TLB generation and snapshots the
active-vCPU mask minus the origin CPU. This produces an explicit remote
shootdown target set independent of host threads. A matching generation and
target bit are required for every acknowledgement; another mutation and target
deactivation are rejected until the pending mask reaches zero. The boot
self-test publishes private generation mailboxes, sends a dedicated DPL0
LAPIC TLB interrupt, reloads CR3 on every target AP, and waits for matching
acknowledgements. The generation is sampled before the flush. This control
interrupt remains deliverable while r3 software IRQs are disabled or a CPL3
notification handler is active; both cases are exercised by the smoke tests.
Per-vCPU
observed-generation caching and production batching remain.
