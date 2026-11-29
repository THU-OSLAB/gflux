# Host module lifecycle

The module owns two character devices. `/dev/flux` carries instance control and
the shared control page; `/dev/flux_mm` carries the paired application page
tables, aliases and fork gates. A worker that needs interrupts binds a software
IRQ endpoint through `FLUX_DEV_IO_BIND_WORKER_IRQ` on `/dev/flux`; the endpoint
posts the worker signal and keeps a per-vector pending mask that the receiver
drains.

The symbol resolver prepares the ftrace and memory hooks. Module initialization
fails when a required host kernel symbol cannot be resolved.

Per-CPU state is allocated with the instance context, and CPU hotplug has no
per-CPU module state to restore.
