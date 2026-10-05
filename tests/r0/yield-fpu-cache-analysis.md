# FPU state traffic and the UP/SMP cache hypothesis

2026-10-05. Measurements do not support frequent full AVX-512 saves or a
large L2/LLC eviction cliff as the main cause of the current yield gap.
Thread yield executes more instructions in the SMP kernel while producing
fewer L1D replacements. Process yield has more L1D traffic; a partial
L1/L2-hit effect remains possible and is not assigned an exact cost.

Appendix A of the [NSDI 2025 Aspen paper](https://www.usenix.org/system/files/nsdi25-guo.pdf#page=17)
describes random pointer chasing near a cache-capacity boundary. Additional
vector-state storage can evict application data and amplify preemption
cost. This is distinct from extra cores competing for LLC/DRAM; the earlier
one-worker SMP comparison did not exclude it.

The workload here is the original Flux AE yield benchmark, not a
reproduction of that paper's pointer-chasing experiment. Production images
use `799c6c453269db9ddc6dc8d6a7b26f4003c7c6bc`, complete MPK/rseq,
PREEMPT_NONE/HZ100/noautogroup, and benchmark affinity to physical CPU3.

## Actual FPU paths

Temporary diagnostic images count actual XSAVE, XSAVEOPT and XRSTOR
instructions plus control saves and same-mm shared restores. Per-task
counters reset at child creation and print at exit. They cover benchmark
task lifetimes, including startup and exit. Their elapsed times are not
performance evidence: instrumentation changes code/layout. Original AE
ELFs retain one million thread yields or 20,000 process yields.

| Kernel / case | XSAVE | XSAVEOPT | Control saves | XRSTOR | Shared restores |
| --- | ---: | ---: | ---: | ---: | ---: |
| UP thread | 126 | 1 | 1,454,487 | 263 | 1,454,353 |
| SMP, one worker, thread | 145 | 1 | 1,440,568 | 287 | 1,440,429 |
| UP process | 145 | 2 | 24,988 | 25,139 | 0 |
| SMP, one worker, process | 145 | 2 | 24,827 | 24,978 | 0 |

Full vector saves are rare in both thread configurations, not one per
yield. Their dominant paths retain FP controls and pool caller-clobbered
vector state within one mm. Control saving touches control/header fields
rather than the complete vector payload.

Process yield restores isolated state across different address spaces.
Its XRSTOR count is high, but an invocation does not prove a full vector
payload was read: the control-only path supplies an initialized vector
image via XSTATE_BV. These counters do not measure transferred bytes or
component residency. Exact-state paths remain fully preserved.

Target NFS evidence is under `flux-gr3-yield-fault-20261005/`:
`diagnostics/fpu-count-summary.json`,
`regressions/{up,smp}-fpu-count-{thread,process}/`, and
`sources/fpu-count-probe/`. All five instrumented source files were restored
after frozen probe-image builds. Production source was not modified.

## Hardware counters without sampling interrupts

Unmodified frozen production images are measured with an identical preload
library that sets affinity and waits in a constructor. `perf stat` counters
start disabled, enable after initialization, and disable in the parent's
destructor before VM teardown. The window includes main, fork/thread
startup and cleanup, plus a short handshake wait. Boot, initramfs and ELF
scanning precede it. This is not a perfectly isolated yield-loop window.

Events count guest execution on physical CPU3, including R0/R3/App, with
no PMI sampling. All six grouped events run 100% without multiplexing.
Thread runs use ten million yields; process runs use four children with
one million yields each. These are diagnostic lengths and include preload
control, so they do not replace formal acceptance using unchanged AE ELFs.

Three repetitions rotate variant/case order in fresh VMs, with no concurrent
compiler or VM. Values are medians per worker denominator operation; parent
work is included. UP/SMP-one-worker both have two outer CPUs on host 2/3;
SMP-three-worker uses the same SMP ISO with four outer CPUs on host 2–5.

| Kernel / workers / case | Cycles | Instructions | L1D replacements | L2 requests | L2 misses | LLC misses |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| UP / 1 / thread | 863.21 | 2702.83 | 0.33892 | 0.41910 | 0.00158 | 0.00095 |
| SMP / 1 / thread | 1255.89 | 3427.10 | 0.07492 | 0.24308 | 0.00179 | 0.00072 |
| SMP / 3 / thread | 1254.07 | 3418.21 | 0.05448 | 0.25113 | 0.00457 | 0.00142 |
| UP / 1 / process | 3808.01 | 2984.04 | 46.23721 | 46.77962 | 0.00856 | 0.00571 |
| SMP / 1 / process | 4474.14 | 3686.74 | 58.73246 | 70.21930 | 0.00989 | 0.00575 |
| SMP / 3 / process | 4447.25 | 3674.15 | 57.74163 | 73.97734 | 0.02017 | 0.00748 |

`L1D.REPLACEMENT` counts line replacements, not simply retired load misses.
L2 events cover their demand/prefetch/RFO/code categories; LLC misses are
not a measurement of DRAM bandwidth. Definitions are in
[Intel's Sapphire Rapids catalog](https://github.com/intel/perfmon/blob/main/SPR/events/sapphirerapids_core.json).

Thread instructions increase about 26.8% from UP to SMP-one-worker, while
L1D replacements decrease and L2/LLC misses remain far below one per op.
This does not match a large data-cache eviction cliff as the explanation
for the roughly 45% cycle increase. CPI rises from about 0.319 to 0.366;
the events cannot allocate this to individual fences/locks, instruction
cache behavior, or execution dependencies.

Process instructions increase about 23.5% and cycles about 17.5%; CPI falls
from about 1.275 to 1.214. L1D replacements increase by about 12.5 per op,
but almost all L2 requests hit and LLC miss rates barely change. Additional
L1/L2-hit traffic may contribute, but the measurements do not show frequent
evictions into deeper cache/memory that explain the whole gap.

Raw evidence is in `diagnostics/cache-pmu/`: phase source/library, runner,
configs, image/ELF/library hashes, controlled windows, CSV counters, all
18 runs and summary. The first smoke launch failed because a mount target
could not be created under the read-only root; its disabled counters are
retained and excluded. The corrected smoke run is separate from the matrix.

## Conclusion and limits

Additional SMP execution work is the most supported direction, including
synchronization, SRCU/RCU, per-CPU and MM-cid paths. Individual contributions
are not established, and every cache-layout or L1 instruction-cache effect
is not excluded. A synthetic pointer-chasing capacity sweep could reproduce
the paper's mechanism but would not establish it as the cause here. No
such sweep or unsupported bandwidth conclusion is claimed in this report.
