# Linux host module

Build with `make kmod KDIR=/usr/src/linux-headers-<release> GFLUX_MM=... RING2=...`.
The module Makefile selects one entry and one mm backend at build time.

| GFLUX_MM | RING2 | Module | Execution |
| --- | --- | --- | --- |
| shadow (default) | 0 (default) | gflux.ko | CPL3 guest on the host mm |
| shadow | 1 | gflux.ko | CPL2 guest with minimal supervisor mappings |
| shadow | pks | gflux.ko | CPL2 guest with Linux upper half and private entry aliases |
| detach | pks | gflux_detach.ko | Linux execution mms, trusted host thread only |

`entry/syscall.c` owns the Linux syscall target and LSTAR handoff.
`entry/pks.c` checks hardware availability on all online and incoming CPUs.
Both backends share vCPU registration machinery, preemption notifications,
timer, POST, HALT and host descriptor events. Their binding lifetimes and
translation ownership differ. Guest pages are never global.

## Detach

A control thread opens `/dev/gflux_detach`, registers shared RAM and creates
an aspace per independent execution mm. REGISTER_RAM and ASPACE_CREATE,
ASPACE_DESTROY and ASPACE_BIND use the same commands as shadow. MAP and
UNMAP project explicit shmem ranges. A registered thread binds a key,
executes ordinary Linux syscalls and binds zero to return. Disable rseq
before registration. The execution mm has no control TLS or libc stack.
Linux owns the page tables and PCIDs. Local VMA edits keep the current mm.
Edits to another aspace restore the caller before returning.

This backend currently supports trusted CPL3 workers only. Its LSTAR entry
handles BIND and forwards ordinary syscalls to Linux. It has no protected
CPL2 guest return or application trap path yet. Do not run untrusted code
on it. The full guest, its host process and the RUN protocol use shadow.

## Shadow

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

Build the guest with the same entry ABI. Both CPL2 modules use the same
guest binary. All three modes share the CPU-local root slots. BIND selects a resident
root or delegates to the host ioctl. CPL3 loads the selected root at RUN.
CPL2 can load it immediately. An invalidation covers inactive slots, too.
Only the active reference follows a vCPU across a context switch.

The experimental PKS module requires unused hardware PKS on every CPU.
Build its matching CPL2 guest as well. The guest checks the switch_root
hint before returning. On hosts with usable PCIDs the module assigns 16
application slots and a separate tag to the existing supervisor root.
With more than four live slots it switches to that root for guest kernel
work and selects the application at RUN. Smaller working sets can use a
direct IRET. Fast PTE publication runs on either root. Linux I/O, blocking
faults and IRQ handling still use the host mm. Guest mappings stay
non-global. Entry aliases require local PGE management in both CPL2 modes.

The ring2 guest kernel owns one supervisor mapping tree per instance.
Application roots borrow its P4D links. The host MMU notifier clears the
shared leaves directly by host VA and invalidates every CPU running the
instance. Application mappings use their own reverse maps. A host IRQ
returns through the host process trampoline, restoring the interrupted
vCPU's frame when it arrived in the guest kernel.
