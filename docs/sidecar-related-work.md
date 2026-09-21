# Sidecar design notes from Caladan and Junction

Caladan uses a dedicated IOKernel core for global allocation. Runtime queueing
signals live in shared memory; the top-level allocator runs roughly every
10 microseconds and issues core scheduling operations asynchronously. Its
allocator considers policy constraints and core affinity rather than treating
the first free bit as a final scheduling policy.

Junction retains the dedicated scheduler-core model and pins an idle kThread to
each granted core. It avoids polling every instance indiscriminately by using
event queues and a timer wheel, and uses an explicit yield operation when a
runtime voluntarily returns a core.

gFlux adopts only the parts already justified for its first milestone:

- one permanently pinned sidecar core owns allocation state;
- gflux instances receive explicit owner-tagged core leases;
- workers report lifecycle state through shared-memory control messages;
- timer interrupts wake the sidecar without introducing a scheduler in r0.

The current spin-serialized mailbox is deliberately limited to rare lifecycle
messages such as `WORKER_READY`. It is not the final high-frequency allocator
interface. Before implementing dynamic redistribution, replace polling and the
global queue with per-instance signal slots or event queues, add asynchronous
grant/revoke acknowledgement, and measure the control-loop budget. Networking
and Caladan's interference controllers remain out of scope.

Primary references:

- [Caladan source](https://github.com/shenango/caladan)
- [Caladan OSDI 2020 paper](https://www.usenix.org/conference/osdi20/presentation/fried)
- [Junction source](https://github.com/JunctionOS/junction)
- [Junction NSDI 2024 paper](https://www.usenix.org/conference/nsdi24/presentation/fried)

