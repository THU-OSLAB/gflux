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
dispatcher consumes r0-only TLB work in a loop, or saves the restored original
context and constructs the next CPL3 notification entry. It retains the
original application's PKRU across this chain and restores that PKRU only
when the application resumes. EOI belongs exclusively to actual LAPIC entry.

The multicore boot regression holds a real CPL3 handler until the BSP has
reposted its active vector twice, posted a different user vector, and posted a
TLB generation request. Every post during the hold must suppress its IPI.
Releasing the handler must complete three user handler invocations in total
(the duplicate pending bit coalesces), acknowledge the TLB generation, and
leave pending empty. Thus a single LAPIC kick drives the whole chain; no later
interrupt can hide a missing return-path pending check.
