# Implementation and evaluation roadmap

## M0: boot baseline

- clean monorepo, host doctor, reproducible QEMU command;
- Rust long-mode entry, COM1, IDT and #PF diagnostic;
- TCG smoke test and KVM boot on `oslab-ar200ca-225h`.

## M1: multicore r0 and control ABI

- local xAPIC, INIT-SIPI AP startup, private stacks, and verified 4-vCPU KVM
  boot are implemented; ACPI/MADT discovery and x2APIC remain;
- permanent vCPU identities and pre-boot one-to-one host pinning are
  implemented; multi-guest allocation policy remains;
- the notification ABI, LAPIC IPI entry, r0-owned CPL3 return frame, DPL3 fast
  gate, and end-to-end TSC probe are implemented; versioned handler registration
  and the final Flux tail-frame layout remain;
- unit/model tests for software-UINTR atomicity are implemented.
- a permanently pinned BSP sidecar and verified periodic LAPIC tick are
  implemented; core leases and worker-ready mailbox validation are implemented,
  while dynamic allocation policy and gflux-r3 timer requests remain.

## M2: address spaces and fault delegation

- r0 code/stacks/descriptors now use a high-half alias and physical accesses
  use an NX supervisor direct map; the retired 0–2 MiB boot window admits
  isolated per-mm runtime pages. Boot probes are relocated away from 4 MiB;
  ordinary static ELF plus musl/glibc regressions now run, with fixed shared
  ranges and broader compatibility work remaining;
- real alternate-PML4 CR3 switching plus CPUID-gated PCID/INVPCID self-test is
  implemented; frame allocation and general four-level construction remain;
- generation-tagged address-space create/clone/activate/deactivate/destroy,
  ownership, stale-handle rejection, and active-vCPU tracking are implemented;
  real CR3/PCID wiring is covered by the boot self-test;
- protected r3 fault entry/return, exact-one-fault retry test, NX data mapping,
  and end-to-end TSC probe are implemented; dedicated fault stack and COW
  benchmark remain;
- one-shot lent page-table validate/revoke and r0-owned TLB generations/remote
  target masks/acknowledgements plus LAPIC-kick transport are implemented;
  retained loans and production batching remain.

## M3: gflux-r3 bring-up

- complete Flux Linux import, direct `arch/flux` copy as `arch/gflux`, and
  `ARCH=gflux` Linux compatibility-object build are implemented;
- Linux C IRQ flags use GS per-CPU shared state and a tested r0 pending poll
  gate; Linux IPI/vector send now uses a lease-checked r0 gate with no SENDUIPI;
  inherited assembly entry/return still requires porting;
- replace the retained host-device interface, UINTR instructions, and signal
  fault bridge;
- host signal receive, deferred-fault injection and its assembly trampolines
  are removed; task-owned direct Linux MM/exception entry and checked register
  resume now pass sleeping-kthread, nested-task-fault, alias-repair and atomic
  fixup tests; the non-MPK init fixture now checks user faults and signal/FS/SIMD
  restoration; MPK application return remains unverified;
- the actual Linux ELF now boots on one leased CPU through initcalls and an
  initramfs `/init` exec attempt, with real sidecar timer IRQs and kernel return;
  native per-mm roots, runtime pages and a guest rewriter now run the non-MPK
  ELF, including JIT restoration and fork/COW/wait regression tests;
- expand ELF/libc/application coverage and native MPK rewriting, then Linux SMP,
  per-instance isolation/teardown (r0 SMP alone does not prove these);
- retain compile-time legacy Flux backend only where it helps differential tests.

## M4: security and portability

- CPUID-gated CR4.PKE enablement, pkey-encoded delegated pages, shared ABI, and
  PKRU/PTE tests plus notification/PF return validation are implemented;
  gflux-r3 WRPKRU rewriting and hostile-r3 tests remain;
- AMD/SVM host run with no UINTR exposure;
- fuzz control messages and malformed page tables/return frames;
- threat model and privilege-escalation comparison with Flux kmod.

## Evaluation gates

- decompose Flux #PF latency with TSC probes: signal entry, host repair, guest
  handler, alias/projection work, and return;
- measure Flux fork/page-fault scaling from 1 to available physical cores;
- compare gFlux, Flux, PVM, and nested Linux/KVM for syscall, interrupt/IPI,
  timer, page fault, fork, context switch, and macro workloads;
- report median/p95/p99 cycles, VM exits, host syscalls, and core-normalized
  throughput with fixed CPU/memory placement.
