# Separating r0 addresses from application addresses

r0 links its Rust code, stack, GDT/TSS, IDT and per-CPU state above
`0xffffffffc0000000`; the image still loads physically below 2 MiB. A small
low Multiboot entry creates the mappings and jumps to the high address. APs
start at the existing physical SIPI trampoline, then enter high-half code and
install their own high-half descriptor tables. RIP-relative per-CPU symbol
loads preserve the full VMA; CR3 and hardware PTEs contain physical addresses.

The separate supervisor-only direct map at `0xffff800000000000` covers the
initial 4-GiB physical aperture. Its 2-MiB leaves are NX, with the 3–4 GiB MMIO
window cache-disabled. Page-table access, ELF loading, control-buffer copies,
AP trampoline writes and xAPIC access use this alias. The executable kernel
alias is separate. This prototype still uses a writable executable huge-page
kernel alias; fine-grained r0 W^X and a memory-map-driven direct map remain.

After all AP boot probes, r0 removes the old `0–2 MiB` identity PDE and waits
for TLB acknowledgements. It checks live IP/SP and descriptor-table locations,
upper-level supervisor permissions, direct-map NX/MMIO attributes and physical
CR3. Boot and Linux smoke tests require `low_boot_unmapped=true`.

Each Linux hardware root borrows the protected upper-half mappings, but owns
both low directories. Its first 2 MiB can now hold instance-backed application
pages independently of the kernel template. The real MM self-test switches
between two roots with distinct zero-page and `0x100000` aliases, checks the
data, verifies that writes do not alter the physical boot image, and frees all
private tables without freeing borrowed supervisor mappings.

## Why this precedes executable rewriting

The original Flux `flux/core/rewrite.c` was inspected in full. Its zpoline path
rewrites canonical two-byte SYSCALL to CALL through RAX, using a zero-page NOP
slide and a jump through `0x100010`. Signal restorer handling also uses a
no-stack trampoline and `0x100018`. The implementation includes decoded
instruction boundaries, red-zone adjustments, restore/invalidate records,
shared plan caching and MPK residual-instruction handling; a byte-pattern-only
replacement would not preserve its behavior or security checks.

Moving r0 removes the monitor's conflict with these runtime addresses without
changing application syscalls into an r0 syscall path. It does **not** finish
the rewrite port. Linux runtime pages and per-mm rewrite records are now
connected for the non-MPK configuration, with application-level restoration,
signal and fork tests; see `guest-rewrite.md`. Full decoder compatibility and
native MPK scanning/residual emulation remain open.

The remaining `2 MiB–1 GiB` probe/Linux image/RAM identity mappings and the low
MMIO window are still reserved from application admission. Normal ELF layouts
such as 4 MiB therefore remain unsupported until the remaining CPL3
infrastructure is relocated. No general ELF compatibility or application boot
claim follows from the low-runtime isolation test.
