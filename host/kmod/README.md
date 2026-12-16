# Linux host module

Build `gflux.ko` with `make kmod KDIR=/usr/src/linux-headers-<release>`.
The host needs FSGSBASE, an IDT-based kernel, `pti=off` and
`ia32_emulation=0`. Each host process opens `/dev/gflux` for one instance.
The host registers RAM before entering the guest. A registered host
thread cannot open another context. The per-thread clock accepts the
guest clock event range in nanoseconds and zero for cancellation.

The guest kernel runs in the host process. Applications run on private
page tables. Both run at CPL3. The switcher changes CR3 on application
entry and exit. Host system calls from the guest use the normal Linux ABI.

- `entry/` owns the assembly entry points, LSTAR and the application IDT.
  Application roots share the Linux kernel half except for the IDT path.
- `switcher.c` tracks per-CPU application roots, tag selection and TLB invalidation.
- `vcpu.c` registers host threads and handles scheduling, HALT, POST and
  timers. `event.c` delivers descriptor readiness to guest CPUs.
- `context.c` manages instance lifetime. `aspace.c` publishes and revokes
  application mappings and tracks host invalidations. `pgtable.c` owns
  the page tables. `vmalloc.c` maps guest RAM into the host process.
