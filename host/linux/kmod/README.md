# Host module lifecycle

`/dev/gflux` exposes the shared control page and host CPU count.
`/dev/gflux_mm` belongs to one host mm. It owns guest RAM registration,
application shadow roots, and the host threads that run them. A guest task
switch binds a shadow root without changing the host mm. Each published leaf
holds a backing-page reference through the final TLB shootdown.

The guest kernel runs on the host mm. Kernel vmalloc views are mapped there
from guest RAM; application virtual addresses are resolved in the guest's
software page tables instead. `THREAD_STATE`, `POST`, `TIMER`, and `HALT`
register shared switcher state and deliver guest events.
