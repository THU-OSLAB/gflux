/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FLUX_X86_MPK_H
#define _FLUX_X86_MPK_H

static inline void flux_mpk_enter_kernel(void)
{
	__asm__ __volatile__("xor %%eax, %%eax\n\t"
			     "xor %%ecx, %%ecx\n\t"
			     "xor %%edx, %%edx\n\t"
			     ".byte 0x0f, 0x01, 0xef\n\t"
			     :
			     :
			     : "eax", "ecx", "edx", "memory");
}

#endif /* _FLUX_X86_MPK_H */
