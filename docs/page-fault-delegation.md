# Page-fault delegation

The executable prototype gives every ring-3 AP a distinct initially absent
2 MiB data mapping. Its first load traps once into r0. r0 validates that the
fault is a non-present CPL3 read at the address assigned to that vCPU, stores the
hardware return frame in supervisor-only memory, and redirects execution to the
registered ring-3 fault handler.

The handler returns through a DPL3 commit gate. r0 revalidates the saved request,
installs a user/read-write/NX huge-page leaf, invalidates the local translation,
and restores the original frame. The faulting load is retried by hardware. Only
after that load succeeds does ring 3 enter a separate success gate. The smoke
test requires exactly one #PF per AP and measures cycles from r0 #PF entry until
the post-retry success gate.

This proves a single guest-exception delegation path without host signals. It
does not yet prove the final shared-page-table fast path: the current commit gate
asks r0 to install the leaf. The next step is to lend a dedicated leaf page-table
page to gflux-r3, let it prepare the entry directly, and have r0 validate only
ownership, U/S, W^X, MPK, physical-frame capability, and TLB generation on
commit.

