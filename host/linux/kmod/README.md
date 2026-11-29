# Host module lifecycle

The UINTR notification vector is shared with KVM. Before replacing its callback,
Flux records the actual handler, validates its text address and pins its owning
module when applicable. Flux forwards notifications to that handler as well as
its own UINTR path. Unloading restores the recorded handler only while Flux
still owns the callback slot; a later owner's callback is preserved.

Restoring the pointer is followed by an RCU grace period before freeing state
or dropping the original owner's module reference. Registering a module-local
dummy function at exit would leave a dangling callback after module text is
freed. The same cleanup applies when later initialization fails.

The compatibility code uses the project's existing symbol resolver because
stock Linux exports the setter without a getter. If the callback slot or text
validation helpers cannot be resolved, initialization fails before taking over
the vector. This is a checked compatibility path, not a stable Linux API.

Per-CPU setup requires hardware UINTR support and no existing CR4.UINTR or
XSS[14] owner. It saves the disabled host's UINTR MSRs before enabling Flux.
CPU teardown restores those MSRs and the original disabled feature bits while
preserving unrelated CR4/XSS bits. CPU hotplug callbacks apply the same lifecycle
to CPUs brought online or taken offline while the module exists. Scheduler
tracepoints are unregistered and drained before their state is released.

`tests/posted_irq/` contains isolated guest modules that link the production
callback lifecycle implementation. They exercise repeated load/unload with
background IPIs, forwarding, original-owner pinning, failed-init rollback and
replacement-owner preservation. Run them through
`artifact/scripts/flux/check-posted-irq.sh` in QEMU TCG using matching stock kernel
headers and bzImage. Do not insert the fixture modules into the physical host.

The callback lifecycle passed the two-vCPU stock 6.8.0-146 guest checks. Full
native UINTR execution, hardware MSR restoration and CPU hotplug restoration
still require a UINTR-capable validation environment; TCG cannot exercise those
hardware paths. This does not establish arbitrary KVM/UINTR context coexistence
or coordination with other modules that modify the same global slot.
