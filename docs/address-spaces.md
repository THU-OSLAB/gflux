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
identity, root alignment, and vCPU bounds. Wiring the returned root into CR3/
PCID, allocating page-table roots, and remote TLB generations are the next
hardware steps.

