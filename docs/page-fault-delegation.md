# Page-fault delegation

The executable prototype gives every ring-3 AP a distinct initially empty leaf
page table covering a 2 MiB data range. The test touches 32 consecutive 4 KiB
pages. Each load traps once into r0. r0 validates that the fault is a
non-present CPL3 read in the range assigned to that vCPU, stores the hardware
return frame in supervisor-only memory, and redirects execution to the
registered ring-3 fault handler.

Each AP owns a dedicated 4 KiB leaf page-table page. r0 temporarily lends that
page to the handler through a user/read-write/NX alias and supplies one
capability-bound PTE value. Ring 3 writes the leaf directly and returns through
the DPL3 commit gate. r0 validates all 512 entries (only PTE[0] may equal the
authorized physical frame and flags), revokes the writable alias, invalidates
the alias and fault translations, and restores the original frame. The faulting
load is retried by hardware. Only after that load succeeds does ring 3 enter a
separate success gate. The smoke test requires exactly one #PF per AP and
measures cycles from r0 #PF entry until the post-retry success gate.

The page is re-lent for every fault; validation accepts only the exact committed
prefix and requires all later entries to remain empty. This proves a single
guest-exception delegation path and a lend/validate/revoke
shared-page-table protocol without host signals. The next step is to replace
the fixed per-vCPU test capability with address-space ownership metadata and
TLB generations, then retain or batch writable loans safely for real gflux-r3
fault and fork workloads.

The validator has negative tests for an extra unowned slot, a substituted
physical frame, executable permission, and an out-of-range capability index.
