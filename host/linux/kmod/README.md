# Host module lifecycle

The module owns two character devices. `/dev/flux` carries instance control and
the shared control page; `/dev/flux_mm` carries the paired application page
tables, aliases and fork gates. A worker that needs interrupts binds a software
IRQ endpoint through `FLUX_DEV_IO_BIND_WORKER_IRQ` on `/dev/flux`; the endpoint
posts the worker signal and keeps a per-vector pending mask that the receiver
drains.

The compatibility code uses the project's existing symbol resolver for the
ftrace and mm hooks. If a hook symbol or text validation helper cannot be
resolved, initialization fails before any state is published. This is a checked
compatibility path, not a stable Linux API.

Per-CPU state is allocated with the instance context, and CPU hotplug has no
per-CPU module state to restore.

`tests/posted_irq/` contains isolated guest modules that link the production
posted-interrupt lifecycle implementation of the previous interrupt transport.
They are kept as fixtures for the removal audit and are not part of the module.
