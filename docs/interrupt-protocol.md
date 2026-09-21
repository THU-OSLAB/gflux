# Software-UINTR protocol (draft v0)

The shared state uses atomics but r0 remains the authority. A notification is a
level-triggered pending bit. The protocol must not rely on an interrupt edge
being observed while ring 3 changes its enable flag.

```text
producer:                          consumer/r3 enable:
  pending.fetch_or(mask, Release)     old = state.fetch_or(ENABLED, SeqCst)
  old = state.fetch_or(KICK, SeqCst)   if !(old & IN_HANDLER):
  if old & ENABLED &&                 if pending.load(SeqCst) != 0:
     !(old & IN_HANDLER):                state.fetch_or(KICK, SeqCst)
      send LAPIC kick                    enter r0 fast gate
```

The r0 return path performs the serialized claim:

```text
disable local guest interrupts
if enabled && !in_handler:
    bit = highest_priority(pending)
    if bit exists and pending.fetch_and(!bit, AcqRel) contained bit:
        in_handler = true
        enabled = false
        build validated ring-3 interrupt frame
        iretq to registered handler
enable local guest interrupts as appropriate
```

Handler return clears `in_handler` in r0 and repeats the claim before resuming
the interrupted context. Pending bits coalesce like UIRR. Disabling clears
`ENABLED` with a Release fetch-and, preserving the other state-word bits.

## Atomicity argument

This removes the classic lost-wakeup race: either the producer observes enabled
and prompts an r0 check, or the enabling consumer observes pending and enters
r0. Release/Acquire pairs alone are not a full cross-variable proof. The
prototype therefore uses one atomic state word (`enabled`, `in_handler`,
`kick`) plus a pending bitmap and sequentially-consistent rendezvous operations.
In the single global SC order, both sides cannot observe the other's old value.
`notify.rs` contains an exhaustive test of all six order-preserving interleavings
of the two producer steps and two enabler steps.

## Relationship to posted interrupts

Posted interrupts/APICv are a host KVM acceleration, not a guest-visible API.
gflux-r0 programs ordinary LAPIC vectors and device MSI/MSI-X. When the host can
post the corresponding virtual interrupt, KVM delivers it to the running vCPU
without a VM exit; AMD can provide the analogous behavior through AVIC. The
shared software-UINTR protocol begins after that architectural guest interrupt
has entered r0, so no Intel PID address or KVM-private interface appears in the
r0/r3 ABI.

## Executable bring-up test

The current r0 assigns vector `0xf1` to the notification path. Each AP installs
a private GDT/TSS/RSP0, enables its own `SoftUintr`, and enters a CPL3 pinned
idle loop. The sender posts vector bit 0 in the target bitmap before issuing the
LAPIC IPI; the hardware interrupt is only a kick. On arrival, the interrupt
entry saves every GPR and claims the already-published bit. r0 copies the interrupted RIP/CS/RFLAGS/
RSP/SS into an r0-only return slot and rewrites the hardware frame to enter the
registered CPL3 handler. The handler invokes the DPL3 `int 0xf2` fast-return
gate; r0 validates the active slot, restores the original frame, completes the
notification state, and only then publishes an acknowledgement.

The BSP runs a correctness probe and a 64-sample TSC latency probe over that
complete IPI-to-CPL3-handler-to-resume path. User payload text and stacks occupy
two dedicated user-accessible 2 MiB mappings; the identity-mapped r0 image and
AP stacks remain supervisor-only. Handler addresses and stacks are registered
and validated through the versioned gate.

The synthetic entry writes the exact four-word hardware layout expected by
Flux: `UIRRV`, interrupted `RIP`, `RFLAGS`, and `RSP`. Existing Flux entry code
can therefore reuse its frame-copy and register-save logic. The `arch/gflux`
return path must use the r0 fast gate instead of executing Intel-only `UIRET`.

## Pending work at handler return

A sender observing `IN_HANDLER` only posts its pending bit; it deliberately
omits the LAPIC kick. Consequently `complete(true)` is a delivery rendezvous,
not just cleanup. Its pending result must be acted on before resuming CPL3.
The fast-return gate restores the r0-owned interrupted frame, completes the
current delivery, and uses the same pending dispatcher as LAPIC entry. The
dispatcher saves the restored original context and constructs the next CPL3
notification entry. It retains the
original application's PKRU across this chain and restores that PKRU only
when the application resumes. EOI belongs exclusively to actual LAPIC entry.

The multicore boot regression holds a real CPL3 handler until the BSP has
reposted its active vector twice, posted a different user vector, and posted a
TLB generation request. Software notification posts during the hold suppress
their IPI. A separate r0 TLB interrupt must acknowledge its generation while
the handler is still held, without enabling software IRQs or dispatching a
second handler. Releasing the handler then completes three user invocations
in total (the duplicate pending bit coalesces) and leaves pending empty.
The notification chain still has only one notification kick.

## Linux IRQ flags and the enable gate

`arch/gflux/include/asm/x86/irqflags.h` now implements Linux's save, disable,
enable and restore operations using the shared notification state. SMP access
adds Linux's GS-relative `this_cpu_off` to the per-CPU `gflux_irq_state` symbol;
there is no CPU-ID array lookup. The object starts disabled and the future
Linux loader must register its per-vCPU instance before enabling delivery.

`gflux_irq_enable()` performs the SC enable/pending rendezvous and enters the
DPL3 `int 0xf8` poll gate only if work is pending. r0 uses its own registered
state pointer and protected return slot to decide delivery, sharing the normal
pending dispatcher without sending a LAPIC EOI. The inherited UIRET entry and
continuation-return paths still need porting; replacing the Linux C IRQ flags
alone does not remove every UINTR instruction from the final Linux object.

The freestanding C guest probe is compiled against the same `asm/notify.h`
helpers as Linux and linked into the r0 smoke payload. It nests two IRQ saves,
waits for the BSP to post while disabled (which must send no IPI), restores the
inner disabled state, and restores the outer enabled state. The latter must
execute a complete CPL3 handler and return to the C call with pending empty.
It then returns normally to the caller. Separate per-vCPU handler stacks keep
synthetic frames from overwriting the interrupted C stack or its return
address; r0 validates the registered handler stack against that allocation.

The smoke payload's shared notification cache lines are backed in the mapped
user data window and reached from r0 through GS-selected per-CPU pointers.
Return frames and the active-handler authority remain supervisor-only. This
bring-up mapping is not the final isolation of control pages between multiple
Linux instances; the Linux loader and per-instance mappings are still pending.

## Sending from Linux and separating r0 control interrupts

`gflux_uintr_send_ipi()` and `gflux_uintr_send_uvec()` in the copied Linux
`kernel/x86/uintr.c` now use `int 0xf9` through `gflux_notify_send()`. There is
no SENDUIPI instruction or UITT-index lookup in these functions. RDI is the
instance-local destination CPU number, RSI is the software vector (0..63),
and RAX returns zero on an accepted post, `-EINVAL` for out-of-range arguments,
or `-EPERM` for an unassigned destination. Accepted deferred work also returns
zero: the absence of a hardware kick is not a failed send.

r0 obtains the sender from its GS-selected state and translates the target
through a supervisor-only route table derived from the pinned core lease.
Logical CPU 0 is the first CPU leased to that Linux instance; it does not name
the BSP sidecar. The route table is built once before tests release workers;
the send path does not acquire the sidecar allocation lock or scan core owners.
Dynamic lease revocation is not wired yet and must quiesce users of these
routes before reassigning a core.

Flux's timer vector is 1. All software vector numbers remain available to r3;
r0 TLB requests use a separate DPL0 LAPIC vector `0xef` and private generation
mailboxes. The receiver snapshots the generation before invalidating, then
acknowledges that snapshot. Neither software IRQ disable nor an active CPL3
notification handler can block a privileged TLB request.

The C guest send probe rejects malformed destinations/vectors, checks an
unassigned instance-local destination, self-posts vector 1 while disabled and
receives it on re-enable, then sends vector 1 to the next worker through the
same gate used by Linux. BSP checks actual destination entries and the UIRRV
value. Core-lease unit tests cover sparse physical masks and disjoint instances.
