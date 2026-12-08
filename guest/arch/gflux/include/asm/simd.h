/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_X86_SIMD_H
#define _ASM_X86_SIMD_H

#include <asm/fpu/api.h>

/*
 * may_use_simd - whether it is allowable at this time to issue SIMD
 *                instructions or access the SIMD register file
 */
static __must_check inline bool may_use_simd(void)
{
	return irq_fpu_usable();
}

#endif /* _ASM_X86_SIMD_H */
