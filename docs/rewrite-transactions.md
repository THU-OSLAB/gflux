# Guest-owned executable rewrite transactions

The native backend now has R0 protection transactions, exact-byte kernel
uaccess admission, and an in-flight-copy grace period. MPK application
rewriting still returns `-EOPNOTSUPP`: these mechanisms do not replace the
pending instruction scanner, trusted-entry/GS policy, or container privilege
audit described in `guest-mpk.md`.

## R0 projection contract

`MM_REWRITE_BEGIN(handle, start, length)` and `MM_REWRITE_END` take a
generation-tagged Linux mm handle and a page-aligned byte range. The common
service entry checks the original PKRU; handle ownership and the reserved
address-space exclusions are checked before changing state.

BEGIN first walks all populated subtrees in the interval and rejects any
executable hardware leaf. Only after that admission pass does it publish the
per-mm interval and change present leaves to the kernel pkey. A late RX leaf
therefore cannot leave an earlier page partly rekeyed. Sparse regions do not
require an iteration over every absent 4-KiB address.

The interval is not a one-time PTE edit: subsequent `MM_SYNC` calls, including
new page installation and repair after invalidation, inherit its kernel key.
Linux can install final read-only executable PTEs while that data key remains
closed. END requires the exact original interval, restores the application
key without changing final permissions, and retires the interval. Present
permission changes use the existing synchronous TLB-generation protocol.
Empty or already absent mappings need no unnecessary flush.

Nested BEGIN returns `-EBUSY`; invalid END and stale/foreign handles do not
change the active transaction. Inactive-mm destruction clears transaction
state before slot reuse. A transaction protects virtual aliases in one mm;
it is not a global physical-frame ownership proof.

## Linux publication and kernel copies

The existing per-mm rewrite mutex orders executable mapping changes and fork.
Native brk, mremap and madvise now use the same mutex, so they cannot exploit
the temporary non-executable VMA flags to alter a range during rewriting.

Linux briefly takes `mmap_write_lock` when publishing the interval and its
owning task. GUP walks admitted earlier must have finished acquiring their
references before this point. New competing GUPs into an overlapping VMA are
rejected; writable GUP into an executable VMA is rejected even with FOLL_FORCE.
The native build currently has no fast GUP implementation. A build assertion
requires that path to be reviewed before enabling `CONFIG_HAVE_FAST_GUP`.

An address check alone is insufficient for ordinary kernel copies: a task
can pass it, sleep, and perform its store after another task starts rewriting.
Each native mm therefore has a sleepable RCU (SRCU) reader domain. Copy and
clear operations enter it before checking exact-byte admission and leave it
after their final access or exception-table fixup. The publisher releases
`mmap_lock` before waiting for the old SRCU readers to complete. There is no
global reader domain coupling unrelated process address spaces.

Releasing `mmap_lock` is not sufficient: a reader can wait for a fault
resolver which itself needs the publisher's rewrite mutex. Native copy and
clear attempts therefore disable page faults inside their SRCU lifetime.
On an exception-table fixup they leave SRCU and restore the caller's fault
state before resolving the missing page. The resolver follows the MM
retry/lock-release protocol used by `fixup_user_fault`, but preserves the
direct x86 handler's permission rules (including data reads from write-only
VMAs); `lock_mm_and_find_vma` preserves grow-down stack behavior.
The existing task-owned projection transaction avoids a duplicate MM_SYNC
when the Linux PTE setter already installed the hardware mapping.

Every retry enters a new read-side section and rechecks exact-byte admission.
A scalar straddling two pages switches to bytewise REP on the slow path,
which reports the exact unfinished byte. Partial-copy counts and the generic
copy_from_user zero-tail contract are retained. IRQ-off, atomic and explicitly
pagefault-disabled callers never enter the sleeping resolver. The normal
resident scalar/REP paths remain inline, but the added fault-disable counter
updates still require performance measurement.

Generic uaccess into the published interval is rejected even in the owner's
task. Only explicit backend copy helpers accept the mutex owner, process
context and a wholly contained interval. This avoids granting an unrelated
callback permission merely because it happens to run in the owner's task.
Kernel-only reserved ranges are rejected independently of the old syscall
uaccess-depth counter, so kernel workers do not bypass the native policy.

SRCU initialization is per mm, with error cleanup and early clearing of a
possibly fork-copied R0 handle. Normal SRCU destruction occurs in exit_mmap,
where sleeping cleanup is permitted, rather than final atomic mmdrop. The
context destructor also covers failures later in mm_init.

## Backing-page references and permission order

In the native MPK protection path, writable GUP resolves COW and retains the
backing pages until final protection or rollback completes. Admission currently
requires anonymous exclusive base pages, one managed mapping, and only the
mapping reference plus this transaction's GUP reference. Pre-existing I/O
pins or other held references return `-EBUSY`; they cannot be revoked merely
by changing a virtual alias's pkey.

Newly faulted pages can also have ordinary LRU-batch references. The code
drains the local batch first and uses a cross-CPU drain only when an unexpected
reference count remains. It does not subtract an assumed batch reference or
mistake every extra reference for a harmless one. Large folios and backing
with outstanding references are currently refused; safe splitting/copying
and the associated compatibility/performance tradeoff remain open.

The native order is:

1. Publish admission and drain previously admitted kernel copies.
2. Install temporary RW/NX permissions, resolve COW and hold private pages.
3. Begin R0 protection; inspect, rewrite and retain original-byte metadata.
4. Install final permissions while the kernel data key remains active.
5. End R0 protection, release page references, and clear publication.

On failure, W/X revocation precedes END. Restoring the application key before
the final mprotect would create a writable interval after validation. The
legacy host adapter retains its existing alias lifecycle for comparison; the
native ordering is not a claim that the old host backend has these guarantees.

## Regression scope and limits

The R0 test checks atomic RX rejection, wrong ownership, nested/mismatched
transactions, repaired/new-page key inheritance, final RX preservation and
inactive teardown. Linux tests cover a paused admitted reader, competing
copy/clear and GUP operations, owner-only explicit copies, kernel-address
rejection, an outstanding page reference, and forced writable GUP into RX.
The direct sleeping file-fault probe remains outside the nofault copy guard.
A separate copy test attaches the common `filemap_fault` operation to a
scoped read-only VMA over a resident shmem folio. Unlike shmem's own folio
wait, this path drops mmap_lock while waiting. The writer verifies that it
can acquire mmap_lock, publishes an unrelated interval and drains old copies;
the resolver must then execute an mm protection operation before unlocking
the folio. A bounded timeout releases the folio for diagnostic recovery but
fails the test. This isolates the SRCU dependency from an unrelated mmap-lock
dependency; it is not an end-to-end userfaultfd test.
Additional tests cover cold stores/clear, cross-page scalar accesses, revoked
aliases, nested pagefault-disable, IRQ-off cold access, mapped/unmapped partial
copies, zero filling, stack growth and write-only/PROT_NONE permissions.
The MPK build additionally checks that a rejected rewrite leaves the transaction
reusable. These are real kernel tasks and VMAs, not a substitute application.

This remains one Linux scheduler CPU on a multi-vCPU R0 VM. Linux SMP stress,
userfaultfd corner cases, broad large-folio workloads and performance costs
still need evaluation. In particular, per-copy SRCU and per-mm initialization
have costs; no speedup follows from these correctness tests.
The publisher's own population/backend-copy faults remain a separate audit:
moving ordinary copy faults out of SRCU does not make every userfaultfd or
filesystem-resolver dependency under the rewrite mutex safe.

Managed VMA/GUP reference checks do not cover arbitrary privileged physical
memory aliases or all device/kernel code-generation interfaces. The container
capability/device policy, trusted executable bytes, GS integrity and native
MPK scanner must be audited together before advertising secure application
execution. A successful non-MPK application run is not evidence of that
remaining security boundary.

## Verification (2026-09-22)

`make check` passed all 54 R0 tests, four environment tests and the C ABI and
exception tests; the legacy non-executable Linux object rebuilt. The default
raw application and the static musl/glibc fixtures passed KVM/TCG checks,
including the transaction markers above. Each libc run completed 16 pthread
and 16 fork/exec rounds, exercising per-mm SRCU initialization and cleanup.
The restored default image and standalone four-vCPU R0 smoke also passed.
The glibc image passed on `oslab-ar200ca-225h` with four KVM vCPUs pinned to
host CPUs 0–3.

With `CONFIG_GFLUX_MPK=y`, TCG and the pinned 225H run passed the kernel
transaction and failed-rewrite cleanup tests. `/init` then returned `-95`
from the deliberately unsupported native scanner, followed by the expected
"No working init found" panic. This proves the exercised kernel-stage path,
not successful MPK application startup. No host rekey ioctl was invoked.

The broader log audit also exposed a pre-existing host `clock_gettime`
attempt in `arch/gflux/kernel/time.c:read_persistent_clock64`. It returns
unsupported in guest mode and falls back to zero wall time; the libc clock
test covers monotonic time, not valid UTC initialization. Supplying a native
guest wall-clock source remains a separate compatibility task. The audit
must not hide this diagnostic or equate it with a rekey failure.

### Fault-drain follow-up (2026-09-22)

With only the paired pagefault-disable/enable calls removed for a diagnostic
build, the common-file-fault regression reported
`blocked=1 drained=0 value=1 mmap_released=1` and failed after its recovery
timeout. Restoring them reported
`blocked=1 drained=1 value=1 mmap_released=1`. The mmap-lock observation is
important: the original shmem-fault version held that lock and could not
isolate an SRCU deadlock, so it is not used as the causal baseline.

The final default image passed four-vCPU KVM and two-vCPU TCG application
regressions, including all copy-retry/permission markers. `make check` passed
54 R0 tests, four environment tests, and the C ABI/exception checks; the
non-executable Linux object rebuilt. The final glibc and musl images passed KVM/TCG
with 16 pthread and 16 fork/exec rounds per run.

The MPK image passed the fault/copy/transaction kernel-stage tests on TCG and
on the 225H with four KVM vCPUs pinned to CPUs 0–3. Both then reached the
known scanner `-95` failure for `/init`; this remains a negative startup
test, not MPK application success. Actual userfaultfd integration, faults
originating inside the writer's own transaction, Linux SMP and measured
copy-path overhead remain outside this regression's evidence.
