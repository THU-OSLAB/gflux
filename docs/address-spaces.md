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

## Linux-backed roots

The executable Linux port now registers each software PGD during
`init_new_context`, including PID 1's first exec from a kernel task. r0 allocates
an independent hardware PML4 and low PDPT, shares only the infrastructure
entries, and returns a 48-bit `(generation, slot + 1)` handle. Zero names the
kernel-only template. Handle slots are retired rather than wrapping their
generation. A private pinned-worker owner tag authorizes every operation.
The current runtime admits one Linux instance with one leased RAM pool and
one infrastructure template. Owner checks reject foreign handles, but separate
memory pools/templates for multiple live Linux instances are not wired yet.

`guest_mm.rs` has 64 address-space slots and a recyclable table-frame bitmap
for 42–64 MiB. This remains a fixed bootstrap arena, not the final memory
allocator. Common vmalloc PDPTs are created before cloning roots, so later
kernel vmalloc mappings are visible in every mm. The low PDPT is private because
applications and the remaining identity/MMIO mappings occupy the same PML4
slot. Its first PD is also private: ordinary low ELF mappings and runtime pages
replace no shared entry. Only Linux image/RAM is retained from the low
template; boot-probe text/data is absent from Linux process roots.
Protected upper-half r0/direct-map
entries are borrowed and excluded from clearing/freeing; see `virtual-layout.md`.
Kernel threads switch to the template instead of retaining a hidden lazy-mm
reference. `pgd_free` unregisters the software root before Linux recycles it.
Switches currently use a flushing CR3 write with PCID 0; per-mm PCID caching
and observed-generation optimization are not implemented.

Linux remains the authority for VMAs, COW, dirty tracking and userfaultfd.
There is no host VMA tree or host task-mm switch. Range reservation validates
that Linux's chosen interval does not overlap infrastructure; it does not
create a second set of VMAs. `set_ptes` commits up to 512 pages per gate from
the **shared Linux software table**, including inactive child mms. Hardware
tables remain private to r0, not writable active page tables lent to r3.
The software encoding differs from x86: r0 checks every directory address and
leaf frame against the leased pool, translates permissions, and projects a
clean writable PTE read-only until Linux sets its dirty bit. PMD-sized software
leaves expand into hardware base pages. W+X leaves are rejected.

An entire commit batch is validated before any hardware leaf changes.
Allocation failure can retain empty intermediate tables, but not a partially
installed set of leaves. Because Linux PTE setters cannot return an error,
the r3 wrapper synchronously revokes the failed and remaining range if commit
fails; an old hardware PFN must not survive Linux dropping its old page reference.
Identical retries preserve hardware A/D bits and do not invalidate. A fresh
non-present-to-present mapping also needs no invalidation, provided earlier
removals completed their flush. This follows Intel SDM Volume 3A §4.10.4.3;
removal, replacement and permission changes retain synchronous invalidation.

The application window excludes the actual 64–192 MiB Linux image/RAM range,
196–200 MiB boot payload, 3–4 GiB MMIO and 16–32 TiB vmalloc windows. The default
fixture and static libc tests use ordinary low ELF addresses near 4 MiB.
These remaining layout restrictions preclude an unrestricted compatibility claim.
R0 exports these exclusions through boot ABI v2; Linux checks them during
VMA admission, stack growth and randomized heap placement, before any hardware
fault commit. See `libc-compat.md` for the diagnosed glibc failure and tests.
Native rewrite BEGIN/END also retains a per-mm protected interval so later
fault repairs cannot silently restore the application pkey during validation;
see `rewrite-transactions.md`.

Every required invalidation advances an r0-owned TLB generation and snapshots the
active-vCPU mask minus the origin CPU. This produces an explicit remote
shootdown target set independent of host threads. A matching generation and
target bit are required for every acknowledgement; another mutation and target
deactivation are rejected until the pending mask reaches zero. The boot
backend publishes private generation mailboxes, sends a dedicated DPL0
LAPIC TLB interrupt, reloads CR3 on every target AP, and waits for matching
acknowledgements. The generation is sampled before the flush. This control
interrupt remains deliverable while r3 software IRQs are disabled or a CPL3
notification handler is active; both cases are exercised by the smoke tests.
One coordinator serializes mailbox generations across both kernel-template
and application changes. An r0 service waiting for the MM/coordinator lock
polls its private TLB mailbox even with hardware IF clear, allowing another
mutator's shootdown to complete. It does not run a Linux notification handler.
Acknowledgements cannot move backward if polling overlaps an interrupt.
A stopped Linux worker first drops its active mm, switches to the template,
and leaves the online target set under the coordinator. Publishers recheck
online targets after acquiring that lock, so they cannot wait for a parked CPU.

## Verification and remaining integration

The startup test constructs two real roots from shared software tables, maps
the same low and high application addresses to different backing pages,
switches CR3, reads/writes them, rejects a foreign-frame batch without changing
its first leaf, revokes a mapping, refuses active destruction and reclaims all
private table frames. It checks that first mappings and identical retries do
not advance the invalidation generation. A separate multicore probe parks all
APs in CPL0 gates with IF=0; their cooperative polling must acknowledge the
BSP's shootdown before they are released. These tests exercise the real
backend, but do not prove a multi-CPU Linux scheduler or application fork.

The actual non-MPK Linux initramfs ELF now executes with guest-backed runtime
pages and rewritten Linux syscalls. Its application tests cover user faults,
signal/FS/SIMD restoration, JIT rewrite records and fork/COW/wait, all on one
Linux CPU. General ELF/libc compatibility, MPK isolation and Linux SMP remain.
Task-owned direct-fault entry
now passes a sleeping shmem-fault test with a second task faulting while the
first sleeps, existing-PTE alias repair and IRQ-off exception-table fixup;
see `direct-exceptions.md`. That test is kernel-thread coverage; the distinct
application regression is described in `guest-rewrite.md`. Neither establishes
fork performance or multi-CPU Linux correctness.
The same initialization frontier has also been exercised with QEMU TCG's
EPYC CPU model; physical AMD/AVIC validation and performance results remain open.

Design references inspected for this path:

- Flux `kmod/mm/core.c` and `kmod/mm/alias.c`: lifetime references, deferred
  fork construction and separation of Linux COW from host alias machinery.
- [ArceOS `axmm::AddrSpace`](https://github.com/arceos-org/arceos/blob/main/modules/axmm/src/aspace.rs):
  independent address-space roots and sharing only infrastructure mappings.
- [Intel SDM Volume 3A](https://cdrdv2-public.intel.com/671190/253668-sdm-vol-3a.pdf),
  §4.10.4.3: non-present-to-present publication and its prior-invalidation requirement.
