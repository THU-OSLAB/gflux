# Native guest MPK: prerequisites and remaining work

The executable Linux backend still rejects MPK application rewriting with
`-EOPNOTSUPP`. The changes below are prerequisites, not a working secure
container or proof that arbitrary application control flow is isolated.

## Hardware-owned PKRU state

R0 enables x87/SSE/AVX and complete AVX-512 state when available, but never
sets XCR0 bit 9. It captures PKRU separately on exception/notification entry
and restores the validated domain on return. Linux's xstate and signal-frame
mask also excludes PKRU.

XRSTOR selects components with the intersection of XCR0 and EDX:EAX; its
initial-state handling does not restore unselected components. Consequently
an XRSTOR instruction cannot reset PKRU under this guest XCR0 policy. This
differs from the original Flux host environment, where its inspected rewriter
traps XRSTOR and handles a safe subset through residual trampolines.
See Intel SDM Vol. 1 §13.8 and AMD APM Vol. 2's XCR0 definition:
[Intel SDM](https://cdrdv2-public.intel.com/868137/325462-089-sdm-vol-1-2abcd-3abcd-4.pdf),
[AMD APM](https://docs.amd.com/api/khub/documents/sD1_QL~h4Afq2_tvzxqqSQ/content).

R0 reads back XCR0 at each Linux worker's CPU setup. When PKU is available,
it sets application PKRU, executes XRSTOR with only bit 9 requested and an
all-initial-state header, verifies unchanged PKRU, then restores kernel PKRU.
This hardware probe runs at CPL0 on supervisor-only storage; it does not
claim that the currently non-MPK application runs in the application domain.
Any future XCR0 expansion must preserve this invariant or restore the scanner
and residual handling for every new state-changing instruction.

## GS and executable exposure

Linux owns GS as its per-CPU base, unlike the application's FS TLS base.
Guest entry and the C `wrgsbase` helper now use `SERVICE_SET_GSBASE` instead
of emitting WRGSBASE. The common R0 service path checks the original PKRU
before handling the request. The service rejects non-low-half bases, then
writes the inactive GS MSR after trap entry's SWAPGS; it never changes R0's
active per-CPU base. No service call is added to ordinary FS TLS accesses.
The kernel test verifies an invalid base leaves GS unchanged and a valid
same-base update preserves it. In the non-MPK configuration there is no
application/kernel PKRU distinction, so this is not an application-denial test.

Each Linux hardware root now omits the entire 196–200 MiB boot-probe mapping.
The template still serves other pinned R0 workers. Actual Linux uses its own
task-owned entry stacks and copied boot configuration, so it needs no probe
text/data alias. The MM test checks both probe PDEs in each constructed root.
The address interval remains reserved to keep the bootstrap ABI disjoint.

Removing explicit WRGSBASE helpers is not sufficient to protect GS. Application
instructions and arbitrary entry into trusted executable bytes still require
a complete policy: WRGSBASE, segment loads that affect GS, and unsafe PKRU
gadgets cannot be ignored simply because a disassembler starts elsewhere.
Similarly, a kernel-only pkey prevents data access, not instruction fetch.

## Native MPK work still required

- Port and test WRPKRU scanning, decoded residual handling, arbitrary-offset
  and cross-page checks, and trusted entry-code validation. The original Flux
  `flux/core/rewrite.c` was inspected, including its checked-switch recognition,
  MOV/CMP residual forms and XRSTOR trampoline behavior.
- Establish GS integrity at every application-to-Linux entry, including
  exceptions after an application has changed GS. Merely replacing intended
  kernel GS writers does not establish that invariant.
- Replace the host rekey ioctl with guest-owned protection transactions.
  Fault repair must retain the temporary key, and application access must
  remain blocked until final RX permissions are installed. Restoring the
  application key before the final mprotect would leave a writable window.
- Replace host base-VMA uaccess discovery and reject competing kernel writes
  into an active rewrite interval without blocking the rewriter's own copies.
- Run actual MPK applications, adversarial entry/rewrite/return tests, SMP
  races and performance comparisons. Current functional tests cover neither
  all these attack surfaces nor secure multi-instance operation.

## Verification

`make check` passed all 54 R0 tests, four environment tests, and the C ABI and
exception tests. The legacy non-executable Linux object also rebuilt, and the
standalone four-vCPU R0 smoke passed.

The non-MPK raw application regression passed locally with four KVM vCPUs and
two TCG vCPUs after these changes. TCG exposes PKU and ran the XRSTOR probe;
local KVM does not expose PKU. On `oslab-ar200ca-225h` (Core Ultra 5 225H),
four KVM vCPUs pinned to CPUs 0–3 passed the same application regression plus
the GS service and hardware XRSTOR tests. The 16-thread/16-fork-exec static
glibc fixture also passed TCG and the pinned 225H KVM run. No claim of AMD
execution follows from the AMD architectural reference.
