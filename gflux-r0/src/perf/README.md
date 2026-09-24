# R0 performance instrumentation

These features are disabled in production builds:

- `direct-ipi-bench`: pinned CPL3 sender to a different CPL3 worker, with paired
  send/receive timestamps and an empty notification syscall measurement. It uses
  the same syscall number, dispatcher and permission checks as production R3.
- `ipi-path-probe`: receiver-local phase samples for real Linux reschedule IPIs.
- `exception-probe`: phase samples for R0 exception delegation into R3.

Build and measure on the 5418 host. Keep timing runs separate from builds. The
cross-core harness and freestanding payload remain in the outer `tests/` tree;
see `tests/r0/direct-ipi.md` for CPU pinning and timestamp definitions.
