# MPK policy foundation

gflux-r0 detects PKU with CPUID on every vCPU. Supported CPUs enable CR4.PKE and
initialize PKRU to allow all keys before entering the current trusted ring-3
bring-up payload. Unsupported CPUs leave CR4 and page-table protection-key bits
untouched, which preserves the non-MPK portability path.

The delegated data capability uses pkey 1 when MPK is available; key 0 remains
the default. Shared Rust/C ABI constants and unit-tested helpers encode PTE key
bits and PKRU access-disable/write-disable pairs. The lent-page validator binds
the pkey as part of exact PTE equality, so ring 3 cannot substitute another key
during commit.

This is not yet complete application isolation. WRPKRU is unprivileged, so
gflux-r3 must prevent application code from arbitrarily enabling the protected
kernel key, and r0 must validate PKRU at every registered return path. That
requires integration with Flux's existing MPK instruction and signal-frame
policy before hostile application testing.

