# Host module lifecycle

`/dev/gflux` exposes the shared control page and host CPU count.
`/dev/gflux_mm` belongs to one host mm. It owns guest RAM registration,
application shadow roots, and the host threads that run them. A guest task
switch binds a shadow root without changing the host mm. A published leaf
holds no page reference. One MMU notifier per host mm clears leaves when the
host removes or migrates a page. Every shadow PTE table has a metadata block
that records, per slot, the guest RAM page it translates and its links in that
page's reverse map chain; each aspace maps a guest RAM page to the first slot
of its chain, so the notifier finds every VA of a page and a revoke unlinks
exactly its own.

The guest kernel runs on the host mm. Kernel vmalloc views are mapped there
from guest RAM; application virtual addresses are resolved in the guest's
software page tables instead. `THREAD_STATE`, `POST`, `TIMER`, and `HALT`
register shared switcher state and deliver guest events.
