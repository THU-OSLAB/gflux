/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_RETURN_FLAGS_H
#define _ASM_GFLUX_RETURN_FLAGS_H

#include <asm/processor-flags.h>

/* RF only suppresses a hardware instruction breakpoint. The host certificate
 * applies to this CPU's immutable debug-register policy; tracing, TF and XOL
 * still require exact restoration. The caller retains all target validation.
 */
static inline unsigned long gflux_return_rf_flags(unsigned long flags,
		unsigned int user, unsigned int rf_safe, unsigned int traced,
		unsigned int xol)
{
	if (user && rf_safe && !traced && !xol && !(flags & X86_EFLAGS_TF))
		flags &= ~X86_EFLAGS_RF;
	return flags;
}

#endif
