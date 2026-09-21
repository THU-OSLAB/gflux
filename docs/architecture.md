# Architecture baseline

## Trust and placement

The unmodified cloud host runs stock KVM/QEMU. The VM contains two privilege
domains: a small Rust gflux-r0 at CPL0 and one or more Flux/Linux instances at
CPL3. Application code remains isolated from Flux by page tables plus MPK;
gflux-r0 owns CR3, interrupt entry, page-table validation, protection-key
policy, and vCPU assignment.

Each gflux-r0 vCPU is permanently pinned to one host vCPU. gflux-r0 has no
general scheduler. A dedicated pinned sidecar vCPU manages assignment,
timekeeping, and deferred control work; ordinary vCPUs either execute their
bound gflux-r3 instance or idle with interrupts enabled.

## Narrow r0/r3 interface

The first ABI should expose operations, not host implementation details:

- create, clone, activate, and destroy an address space;
- lend/revoke validated page-table pages;
- resolve or delegate one page fault;
- configure protection keys and validate application ranges;
- register a notification entry/stack and send a notification;
- yield/park a vCPU and query monotonic time.

Requests are copied into a shared control page but are authorized from r0-owned
metadata. Ring 3 never supplies an unchecked physical address, CR3 value,
interrupt frame, pkey, or destination vCPU.

## Page-fault fast path

An application fault traps directly into gflux-r0. r0 records CR2/error/RIP in
the current vCPU control page and enters the registered gflux-r3 fault
dispatcher on a protected r3 stack. The dispatcher may edit only lent
page-table pages. A `fault_return` validates ownership, permissions, W^X, MPK
policy, and the observed address-space generation before invalidating the
necessary TLB entry and resuming the original frame. Thus the entire repair is
one hardware exception plus one r0 return, with no host signal round trips.

## Notification fast path

Virtual interrupts arrive at guest r0 through APICv/posted-interrupt delivery.
r0 ORs the notification bit into a per-vCPU atomic pending bitmap. On return to
CPL3 it consumes one deliverable bit and synthesizes the existing Flux UINTR
tail frame. When Flux enables delivery, it uses a compare/exchange protocol on
the shared state; a concurrent producer cannot be lost because the pending bit
is level state, not an edge. The precise state machine and memory ordering are
specified in `interrupt-protocol.md` before implementation.

