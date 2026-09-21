# Software-UINTR protocol (draft v0)

The shared state uses atomics but r0 remains the authority. A notification is a
level-triggered pending bit. The protocol must not rely on an interrupt edge
being observed while ring 3 changes its enable flag.

```text
producer/r0 interrupt:              consumer/r3 enable:
  pending.fetch_or(mask, Release)     enabled.store(true, Release)
  if enabled.load(Acquire):           if pending.load(Acquire) != 0:
      request return-path delivery        enter r0 fast gate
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
the interrupted context. Pending bits coalesce like UIRR. Disabling is a single
Release store; r0 checks `enabled` only with Acquire semantics.

## Atomicity argument still to validate

This removes the classic lost-wakeup race: either the producer observes enabled
and prompts an r0 check, or the enabling consumer observes pending and enters
r0. If both loads observe the old value, the Release/Acquire pairs alone are
not a full cross-variable proof; the fast gate must therefore use a single
combined atomic state word or a sequentially-consistent fence. The prototype
will use one 64-bit state word (`enabled`, `in_handler`, generation) plus a
separate pending bitmap, and validate the interleavings with a model test before
benchmarking.

