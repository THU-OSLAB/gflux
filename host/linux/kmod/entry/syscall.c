// SPDX-License-Identifier: GPL-2.0
/* Shared Linux SYSCALL target and per-CPU entry ownership. */
#define pr_fmt(fmt) "gflux: " fmt
#include <linux/init.h>
#include <linux/static_call.h>
#include <asm/desc.h>
#include <asm/msr.h>
#include <asm/processor.h>
#include "symbols.h"
#include "syscall.h"

/* Linux 7.2 removed the old long-sized MSR aliases. */
#ifdef rdmsrq
#define gflux_rdmsr rdmsrq
#define gflux_wrmsr wrmsrq
#else
#define gflux_rdmsr rdmsrl
#define gflux_wrmsr wrmsrl
#endif

extern const char gflux_switcher_syscall[];
static unsigned long gflux_host_lstar __ro_after_init;

static void gflux_host_syscall_default(void)
{
	BUG();
}

/* A direct tail jump to the original Linux entry, patched at module init. */
DEFINE_STATIC_CALL(gflux_host_syscall, gflux_host_syscall_default);

int __init gflux_syscall_init(void)
{
	/* The compat SYSCALL target Linux installs when IA32 emulation is off. */
	unsigned long ignore_sysret = gflux_lookup_symbol("entry_SYSCALL32_ignore") ?:
				      gflux_lookup_symbol("ignore_sysret");
	unsigned long cstar, sysenter_cs, entry_syscall;

#ifdef X86_FEATURE_FRED
	if (cpu_feature_enabled(X86_FEATURE_FRED))
		return -EOPNOTSUPP;
#endif
	if (boot_cpu_has(X86_FEATURE_PTI)) {
		pr_err("switcher requires the host kernel booted with pti=off\n");
		return -EOPNOTSUPP;
	}
	/*
	 * A 32-bit code segment must not reach a host system call. With IA32
	 * emulation off Linux points SYSENTER at an invalid segment (#GP) and, on
	 * CPUs that implement compat SYSCALL, CSTAR at a stub returning -ENOSYS;
	 * Intel CPUs raise #UD for compat SYSCALL.
	 */
	gflux_rdmsr(MSR_IA32_SYSENTER_CS, sysenter_cs);
	gflux_rdmsr(MSR_CSTAR, cstar);
	if (sysenter_cs != GDT_ENTRY_INVALID_SEG ||
	    (boot_cpu_data.x86_vendor != X86_VENDOR_INTEL && cstar != ignore_sysret)) {
		pr_err("switcher requires the host kernel booted with ia32_emulation=0\n");
		return -EOPNOTSUPP;
	}
	if (!boot_cpu_has(X86_FEATURE_FSGSBASE)) {
		pr_err("switcher requires FSGSBASE\n");
		return -EOPNOTSUPP;
	}

	gflux_rdmsr(MSR_LSTAR, gflux_host_lstar);
	if (!gflux_host_lstar)
		return -EOPNOTSUPP;
	/*
	 * The static call is a direct jump from the switcher entry; the host
	 * entry it reaches then runs its own user-entry mitigations.
	 */
	entry_syscall = gflux_lookup_symbol("entry_SYSCALL_64");
	WARN_ON_ONCE(entry_syscall && entry_syscall != gflux_host_lstar);
	{
		long displacement = gflux_host_lstar -
			((unsigned long)STATIC_CALL_TRAMP_ADDR(gflux_host_syscall) + 5);

		if (displacement != (s32)displacement)
			return -ERANGE;
	}
	static_call_update(gflux_host_syscall, (void *)gflux_host_lstar);
	return 0;
}

void gflux_syscall_load(void)
{
	lockdep_assert_irqs_disabled();
	gflux_wrmsr(MSR_LSTAR, (unsigned long)gflux_switcher_syscall);
}

void gflux_syscall_restore(void)
{
	lockdep_assert_irqs_disabled();
	gflux_wrmsr(MSR_LSTAR, gflux_host_lstar);
}
