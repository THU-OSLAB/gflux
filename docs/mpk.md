# MPK policy foundation

gflux-r0 detects PKU with CPUID on every vCPU. Supported CPUs enable CR4.PKE and
initialize Flux kernel PKRU 0 before entering the current trusted ring-3
bring-up payload. Unsupported CPUs leave CR4 and page-table protection-key bits
untouched, which preserves the non-MPK portability path.

The delegated data capability uses pkey 1 when MPK is available; key 0 remains
the default. Shared Rust/C ABI constants and unit-tested helpers encode PTE key
bits and PKRU access-disable/write-disable pairs. The lent-page validator binds
the pkey as part of exact PTE equality, so ring 3 cannot substitute another key
during commit.

This is not yet complete application isolation. WRPKRU is unprivileged, so
gflux-r3 must prevent application code from arbitrarily enabling the protected
kernel key. Notification and delegated-fault frames now save only Flux kernel
PKRU 0 or app PKRU `0xffffffe3`, switch to kernel PKRU while handling, and
restore from r0-owned metadata. Integration with Flux's instruction rewriting
and signal-frame policy is still required before hostile application testing.

The executable worker now switches to Flux's exact app PKRU after its fault
batch and reports readiness through a dedicated gate. Subsequent notifications
save that interrupted PKRU, switch to kernel PKRU 0 for the gflux-r3 entry, and
restore the app value only through r0-owned return metadata. TCG exercises the
MPK path; non-PKU KVM exercises the key-0 fallback. Application WRPKRU scanning
and rewriting still belongs to the imported Flux runtime.
