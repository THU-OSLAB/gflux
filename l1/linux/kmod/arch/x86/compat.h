/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FLUX_KMOD_COMPAT_X86_H
#define _FLUX_KMOD_COMPAT_X86_H

#include <asm/extable.h>
#include <asm/fpu/types.h>
#include <asm/msr.h>
#include <asm/tlbflush.h>
#include <linux/thread_info.h>
#include <linux/version.h>

#if __has_include(<asm/cpuid/api.h>)
#include <asm/cpuid/api.h>
#endif

/* Linux 7.2 removed the old long-sized MSR aliases. */
#ifdef rdmsrq
#define flux_rdmsr rdmsrq
#define flux_wrmsr wrmsrq
#else
#define flux_rdmsr rdmsrl
#define flux_wrmsr wrmsrl
#endif

/* Linux 6.19 restricts the CR4 exports to KVM modules. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
int flux_x86_compat_init(void);
unsigned long flux_cr4_read_shadow(void);
void flux_cr4_set_bits(unsigned long mask);
void flux_cr4_clear_bits(unsigned long mask);
#else
static inline int flux_x86_compat_init(void)
{
	return 0;
}

#define flux_cr4_read_shadow cr4_read_shadow
#define flux_cr4_set_bits cr4_set_bits
#define flux_cr4_clear_bits cr4_clear_bits
#endif

static inline int flux_rdmsr_safe(u32 msr, u64 *value)
{
	u32 low, high;
	int ret = rdmsr_safe(msr, &low, &high);

	*value = (u64)high << 32 | low;
	return ret;
}

#ifdef TIF_NOTIFY_SIGNAL
#define FLUX_TIF_NOTIFY_SIGNAL TIF_NOTIFY_SIGNAL
#else
#define FLUX_TIF_NOTIFY_SIGNAL TIF_SIGPENDING
#endif

/* Older host headers expose XSTATE_OP through fpu/internal.h. */
#if __has_include(<asm/fpu/internal.h>)
#include <asm/fpu/internal.h>
#endif
#ifdef XSTATE_OP
#define FLUX_XSTATE_OP XSTATE_OP
#else
#define FLUX_XSTATE_OP(op, st, lmask, hmask, err)                       \
	asm volatile("1:" op "\n\t"                                     \
		     "xor %[err], %[err]\n"                             \
		     "2:\n\t" _ASM_EXTABLE_TYPE(1b, 2b,                 \
						EX_TYPE_FAULT_MCE_SAFE) \
		     : [err] "=a"(err)                                  \
		     : "D"(st), "m"(*st), "a"(lmask), "d"(hmask)        \
		     : "memory")
#endif

#endif /* _FLUX_KMOD_COMPAT_X86_H */
