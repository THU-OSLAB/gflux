# Rewrite parity audit against Flux

Reference: Flux AE checkout `8ffa052e4a2cd43070078d98e49169432714ef35`,
`flux/core/rewrite.c` (1458 lines), its native-MM syscall integration and
rewrite headers. Inspected read-only on 5418; no Flux module was loaded.
This is a source comparison plus the FMA4 runtime regressions, not a proof
of complete x86 ISA or adversarial concurrency coverage.

## What needs work

| Area | Flux | gFlux / action |
| --- | --- | --- |
| Instruction coverage | libopcodes decoder | Linux 6.6 decoder omitted FMA4. Added the twenty FMA4 opcodes through a gFlux-only attribute adapter; retain upstream addressing/immediate decoding. Broader library/ISA corpus testing remains needed. |
| Analysis-plan cache | Eight shared slots, up to 2 MiB of original bytes and 1024 patches per slot; hash plus full byte comparison | Not implemented. Worth measuring for repeated exec/dlopen/JIT across processes, not a remedy for steady-state schbench matrix throughput. |
| Checked application WRPKRU sequence | Recognizes a narrowly checked switch to the application PKRU value | gFlux accepts checked gates in trusted image code but traps application WRPKRU. This is stricter compatibility policy, not missing arbitrary PKRU permission. Supporting the benign application sequence needs an explicit policy and mid-instruction/edge tests. |
| fork / userfaultfd lock scope | Original native model differs; do not transplant its host-mm machinery | Current gFlux transaction mutex in `kernel/fork.c` remains held through `dup_userfaultfd_complete()`, which can wait for userspace. A handler that needs the same mm transaction lock can create a lock/event dependency cycle. This is a source-level risk, not a reproduced deadlock in this run; fix/test the release boundary before the wait on both success and failure paths. |

The cache, benign-WRPKRU policy, and fork hook changes are **not implemented by
this audit**. The user-requested FMA4 compatibility fix is the code change in
this round. The decoder adapter is local to `arch/gflux`; no generic Linux
opcode map or R0 ABI is changed.

## Already covered, with architecture-specific differences

| Area | Current gFlux implementation |
| --- | --- |
| Two-byte syscall rewrite | Native zero-page slide, tagged return IP, common Linux syscall dispatch. |
| rt_sigreturn | No-stack jump variant, including recognition of the existing absolute gate-call form. |
| Red-zone adjustment | Instruction-field-based RSP displacement handling, limited to regions containing a syscall; avoids libopcodes text parsing and byte-pattern guessing. |
| Residual MOV/CMP operand gadgets | Trap and emulate supported MOV imm32 / RIP-relative CMP forms, with user-access semantics and record revalidation. Extended MOV registers are supported too. |
| Sensitive byte scans | WRPKRU and WRGSBASE scans include operand bytes, patched output and adjacent executable edges. Do not drop these to accept a library. |
| JIT rewrite lifecycle | Restore earlier bytes, invalidate records, analyze a snapshot, publish sites, patch while NX, and leave failed admission non-executable. |
| fork / exec / unmap metadata | Linux-mm-owned clone/destroy/discard, including committed internal unmaps; not an inherited host-global record pointer. The lock-scope caveat above remains. |
| Concurrent write exclusion | Per-mm transaction lock, task ownership, uaccess drain, pinned private pages and temporary key protection; no global libopcodes decoder lock. |
| W+X / shared executable mappings | Native VMA/PTE admission and XOL policy replace host projection repair. |

## Do not copy the old backend mechanically

- Flux's XRSTOR residual trampoline prevents restoration of PKRU on its host
  setup. gFlux R0 clears XCR0[9], and boot/runtime regressions check that XRSTOR
  preserves PKRU. Copying the old trampoline would add work without supplying
  that missing invariant. Privileged XRSTORS is not a CPL3 bypass.
- Flux's host mappings, `mremap`-allocated metadata, signal/ucontext monitor,
  FS-base repairs and kmod rekey ioctls belong to its old execution model.
  gFlux uses Linux mm/PTE ownership and delegated register frames instead.
- Flux's libopcodes treatment of undecodable bytes or its APX-specific exception
  is not permission to skip arbitrary decoder errors. gFlux currently rejects
  APX-capable MPK admission; new ISA support needs an explicit decoding policy.

## FMA4 verification and remaining scope

Encoding source: [AMD publication 43479, revision 3.04](https://www.amd.com/content/dam/amd/en/documents/archived-tech-docs/programmer-references/43479.pdf),
FMA4 instruction tables. FMA4 uses the three-byte VEX prefix, map 0F3A, 66
mandatory prefix, ModRM/addressing and a trailing /is4 byte. W changes operand
selection, not instruction length. Compatibility decoding does not require
executing or advertising FMA4 on the Intel host.

The regression enumerates 64 valid opcode/W/vector-length combinations, every
truncation of the register form, truncated SIB/disp8 forms, RIP-relative disp32
and address-size override, and rejects scalar L=1, wrong mandatory prefix,
LOCK/REX-prefixed and EVEX variants. It verifies syscall/red-zone patch offsets
and refusal to hide a WRPKRU pattern in a SIMD displacement. It does not
execute FMA4 arithmetic or establish physical AMD execution coverage.

The original failure was the system libm's `c4 e3 f9 6b c2 10` instruction
at file offset `0x32804`. After the fix the same unmodified dynamic schbench
ELF and host libm/libc/loader load and complete under gFlux with MPK enabled.
Broader compatibility should be tracked with a corpus of real libraries plus
generated instruction-boundary/operand cases, not by allowing arbitrary
decode failures to pass through.
