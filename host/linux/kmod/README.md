# Host module lifecycle

The module owns two character devices. `/dev/gflux` carries instance control and
the shared control page; `/dev/gflux_mm` carries the paired application page
tables, aliases and fork gates. A host thread that needs interrupts binds a software
IRQ endpoint through `GFLUX_DEV_IO_BIND_THREAD_IRQ` on `/dev/gflux`; the endpoint
posts the host thread signal and keeps a per-vector pending mask that the receiver
drains.

The symbol resolver prepares the ftrace and memory hooks. Module initialization
fails when a required host kernel symbol cannot be resolved.

Per-CPU state is allocated with the instance context, and CPU hotplug has no
per-CPU module state to restore.
