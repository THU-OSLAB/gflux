/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_KMOD_CPU_REGS_H
#define _GFLUX_KMOD_CPU_REGS_H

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
#define gflux_rdmsr rdmsrq
#define gflux_wrmsr wrmsrq
#else
#define gflux_rdmsr rdmsrl
#define gflux_wrmsr wrmsrl
#endif

/* Linux 6.19 restricts the CR4 exports to KVM modules. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
int gflux_cr4_resolve(void);
unsigned long gflux_cr4_read_shadow(void);
void gflux_cr4_set_bits(unsigned long mask);
void gflux_cr4_clear_bits(unsigned long mask);
#else
#define gflux_cr4_read_shadow cr4_read_shadow
#define gflux_cr4_set_bits cr4_set_bits
#define gflux_cr4_clear_bits cr4_clear_bits
#endif

static inline int gflux_rdmsr_safe(u32 msr, u64 *value)
{
	u32 low, high;
	int ret = rdmsr_safe(msr, &low, &high);

	*value = (u64)high << 32 | low;
	return ret;
}

#ifdef TIF_NOTIFY_SIGNAL
#define GFLUX_TIF_NOTIFY_SIGNAL TIF_NOTIFY_SIGNAL
#else
#define GFLUX_TIF_NOTIFY_SIGNAL TIF_SIGPENDING
#endif

/* Older host headers expose XSTATE_OP through fpu/internal.h. */
#if __has_include(<asm/fpu/internal.h>)
#include <asm/fpu/internal.h>
#endif
#ifdef XSTATE_OP
#define GFLUX_XSTATE_OP XSTATE_OP
#else
#define GFLUX_XSTATE_OP(op, st, lmask, hmask, err)                       \
	asm volatile("1:" op "\n\t"                                     \
		     "xor %[err], %[err]\n"                             \
		     "2:\n\t" _ASM_EXTABLE_TYPE(1b, 2b,                 \
						EX_TYPE_FAULT_MCE_SAFE) \
		     : [err] "=a"(err)                                  \
		     : "D"(st), "m"(*st), "a"(lmask), "d"(hmask)        \
		     : "memory")
#endif

#endif /* _GFLUX_KMOD_CPU_REGS_H */
