# Host module lifecycle

`/dev/gflux` exposes the shared control page and host CPU count.
`/dev/gflux_mm` belongs to one host mm. It owns guest RAM registration,
application shadow roots, and registered vCPUs. A guest task
switch binds a shadow root without changing the host mm. A published leaf
holds no page reference. One MMU notifier per host mm clears leaves when the
host removes or migrates a page. Each application PTE table has a metadata block
that records, per slot, the guest RAM page it translates and its links in that
page's reverse map chain; each aspace maps a guest RAM page to the first slot
of its chain, so the notifier finds every VA of a page and a revoke unlinks
exactly its own.

Each host thread registers one `gflux_vcpu` with `THREAD_STATE`. The vCPU
owns the pinned state page, timer and current address-space reference.
`POST`, `TIMER` and `HALT` deliver events or wait for them. The scheduler
loads the vCPU into the local `gflux_switcher_cpu` and restores the host
entry on switch-out. A host call can sleep or change the binding, so its
return path uses the current CPU's freshly loaded root.

By default the guest kernel runs on the host mm. The switcher saves
`host_cr3` and restores it as `guest_cr3` when the application leaves
`user_cr3`. With `RING2=1` the guest kernel and application share
`guest_cr3` and the host runs on `host_cr3`. Build the module and the
Linux guest and host binary with the same setting. The experimental
ring2 guest root still includes the host kernel half.

The ring2 guest kernel owns one supervisor mapping tree per instance.
Application roots borrow its P4D links. The host MMU notifier clears the
shared leaves directly by host VA and invalidates every CPU running the
instance. Application mappings use their own reverse maps. A host IRQ
returns through the host process trampoline, restoring the interrupted
vCPU's frame when it arrived in the guest kernel.
