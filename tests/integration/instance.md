# Instance CPU terminology and code boundaries

Use these names for cross-layer CPU identities. Linux's own CPU and mlx5
names continue to follow their upstream interfaces.

| Name | Identity | Responsibility |
| --- | --- | --- |
| `host_cpu` | Host Linux logical CPU, possibly an SMT thread | VM CPU pinning |
| `r0cpu` | R0 execution CPU ID (APIC ID) | R0 execution, IRQ destination and resident context |
| `r3cpu` | Linux logical CPU ID within one instance | R3 runqueue, private RX queue and notification endpoint |
| `instance_id` | R3 instance identity | Memory, devices and per-instance CPU state |
| physical core | Host hardware core, potentially with multiple SMT threads | Hardware topology only |

`r0cpu` describes the CPU available to R0, independent of the deployment.
QEMU provides a virtual CPU implementation; bare-metal boot uses a hardware
logical CPU directly. `host_cpu` exists only in the VM launch/pinning layer.
On bare metal, the binding ends at `(instance_id, r3cpu) -> r0cpu`.
The current experiment is validated under QEMU, not on bare metal.

A binding is `(instance_id, r3cpu) -> r0cpu -> host_cpu`. The first
mapping is fixed at boot; the VM runner supplies the second mapping in a VM. Local
elasticity changes which resident runs on an R0 CPU, without changing either map.
For example, the current two-worker experiment uses:

| instance_id | r3cpu | r0cpu | host_cpu |
| --- | --- | --- | --- |
| 1 (LC) | 0 | 1 | 1 |
| 2 (BE) | 0 | 1 | 1 |
| 1 (LC) | 1 | 2 | 3 |
| 2 (BE) | 1 | 2 | 3 |

R0's `lib/cpu_alloc.rs` validates initial R0 CPU leases. It is used only during
boot. `smp.rs::R0CpuState` owns the active resident and hardware TLB mailbox;
`smp.rs::InstanceCpuState` owns one instance's binding, notification and timer.
`elastic.rs::CpuResidency` saves resident continuations and implements local
IRQ/idle handoffs. The clock sidecar does not select runnable R3 tasks.

R3's `kernel/idle.c` contains the current-runqueue check and `arch_cpu_idle()`.
Its FastNet RX thread arms and rechecks its RX CQ before blocking. The idle
task then calls R0 to lend its R0 CPU to BE or wait in HLT. The current
policy still has no idle polling grace period; this refactor does not tune it.

`kernel/instance.c` exposes the boot-time instance ID through the ordinary
read-only `/proc/gflux_instance_id` file. Applications and the experiment
init can identify their instance without R0 sampling or cross-CPU IPIs.

`kernel/cpu_stats.c` is optional diagnostic code, built only with
`CONFIG_GFLUX_CPU_STATS=y` (default off). `/proc/gflux_cpu_stats` samples
each online R3 CPU on demand and prints `r3cpu r0cpu instance_id` plus
the R0 CPU's cumulative handoff/preemption/HLT counters. R0 continues to
maintain those counters when the R3 reader is omitted. Neither startup nor
idle eligibility depends on the diagnostic interface.

Build the native workloads with `artifact/co-location/build.py --image` for
normal operation, or add `--cpu-stats` to collect experiment evidence.
