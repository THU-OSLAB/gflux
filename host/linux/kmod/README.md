# Linux host module

Build with `make kmod KDIR=/usr/src/linux-headers-<release> GFLUX_MM=... RING2=...`.
The module Makefile selects one entry and one mm backend at build time.

| GFLUX_MM | RING2 | Module | Execution |
| --- | --- | --- | --- |
| shadow (default) | 0 (default) | gflux.ko | CPL3 guest on the host mm |
| shadow | 1 | gflux.ko | CPL2 guest with minimal supervisor mappings |
| shadow | pks | gflux.ko | CPL2 guest with Linux upper half and private entry aliases |
| detach | pks | gflux_detach.ko | CPL2 guest and CPL3 applications on Linux execution mms |

`entry/syscall.c` owns the Linux syscall target and LSTAR handoff.
`entry/pks.c` checks hardware availability on all online and incoming CPUs.
Both backends share vCPU registration machinery, preemption notifications,
timer, POST, HALT and host descriptor events. Their binding lifetimes and
translation ownership differ. Guest pages are never global.

## Detach

Use the same configuration for the module, guest and Linux host process.

```sh
make kmod GFLUX_MM=detach RING2=pks KDIR=/usr/src/linux-headers-6.8.0-155-generic
make -j24 build GFLUX_HOST=linux GFLUX_MM=detach RING2=pks KCONFIG=linux_full_defconfig SMP=1 MAX_CPUS=4
```

Load `gflux_detach.ko` on a PKS-capable x86-64 kernel with PTI, FRED and
IA32 emulation disabled. The device is `/dev/gflux_detach`. The image feature
bit must match the host executable. The loader shares writable ELF segments
through instance memfds. Each execution mm gets the same supervisor image,
RAM and vmalloc aliases, plus its own application VMAs. Pure constants
stay file-backed and zero blocks in writable segments stay sparse.
A detach fork passes its bound parent key to ASPACE_CREATE. Where Linux
provides copy_p4d_range, only matching supervisor image VMAs inherit
present translations. Exec, RAM and application pages remain demand-driven.

The first RUN binds the host thread. BIND between applications switches the
Linux mm directly. A guest kernel thread can retain the previous binding.
LEAVE restores the control mm, signal mask and control continuation before
the external runtime is used. Host threads unregister rseq before entry.

CPL3 SYSCALL and application faults enter the guest through the switcher.
CPL2 calls use a DPL2 interrupt gate with the native Linux register ABI.
Linux returns through a separate, immutable CPL3 instruction sequence.
File I/O uses the Linux syscall table. The application and guest keep
the same PKRS mask, IDT and hardware stacks. The guest can IRET directly
when there is no pending event or publication. The pinned state page also
holds the K1 entry stacks. SWAPGS selects its alias on application entry.
The switcher restores Linux GS from CPU-local host metadata before calling
Linux. The host GS and execution alias must be in opposite canonical halves.
Linux owns PCIDs, page tables, reclaim and TLB invalidation. The module
leaves PGE unchanged. This backend is experimental and uses Linux mm
internals tested on Ubuntu 6.8.0-155-generic.

## Shadow

The module registers the misc device `/dev/gflux` with mode 0600. Each open
file belongs to one host mm. It owns guest RAM registration,
application shadow roots, and registered vCPUs. A guest task
switch binds a shadow root without changing the host mm. A published leaf
holds no page reference. One MMU notifier per host mm clears leaves when the
host removes or migrates a page. Each application PTE table has a metadata block
that records, per slot, the guest RAM page it translates and its links in that
page's reverse map chain. Each application root starts with one stripe, or five
when at least two vCPUs are registered. The count stays fixed. A 2 MiB
VA range selects one stripe. Its XArray lock protects the PTE table,
presence bitmap and reverse map together.
A revoke takes one stripe at a time. The notifier scans all stripes to
find every alias of a host page. Only nonempty tables need draining on
seal. The last reference frees the root's own table pages. A missing
directory or metadata block is allocated on demand. RUN can only try
nonblocking allocation and delegates failures to the sleepable ioctl.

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

In both CPL2 modes each instance maps a CPU-local alias to the running
vCPU's pinned state page on load and clears it on unload. With PKS, one
read-only TSS per CPU points at these fixed virtual addresses across all
instances. The actual entry stacks are private to each vCPU.

The experimental PKS module requires unused hardware PKS on every CPU.
Build its matching CPL2 guest as well. The guest checks the switch_root
hint before returning. On hosts with usable PCIDs the module assigns 16
application slots and a separate tag to the existing supervisor root.
Application syscalls and synchronous exceptions enter the guest on the
interrupted root regardless of the syscall number and number of resident
roots. An ioctl returning from Linux can resume on the supervisor root.
Fast PTE publication runs on either root. Linux I/O, blocking
faults and IRQ handling still use the host mm. Guest mappings stay
non-global. Entry aliases require local PGE management in both CPL2 modes.

The ring2 guest kernel owns one supervisor mapping tree per instance.
Application roots borrow its P4D links. The host MMU notifier clears the
shared leaves directly by host VA and invalidates every CPU running the
instance. Application mappings use their own reverse maps. A host IRQ
returns through the host process trampoline, restoring the interrupted
vCPU's frame when it arrived in the guest kernel.
