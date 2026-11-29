/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_BITOPS_COMPAT_H
#define _ASM_GFLUX_BITOPS_COMPAT_H

static __always_inline bool
arch_xor_unlock_is_negative_byte(unsigned long mask, volatile unsigned long *addr)
{
	bool negative;

	asm_inline volatile(LOCK_PREFIX "xorb %2,%1"
		: "=@ccs" (negative), "+m" (*(volatile char *)addr)
		: "iq" ((char)mask) : "memory");
	return negative;
}
#define arch_xor_unlock_is_negative_byte arch_xor_unlock_is_negative_byte

#endif
