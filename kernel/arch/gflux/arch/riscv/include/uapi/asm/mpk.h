/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_ASM_FLUX_RISCV_MPK_H
#define _UAPI_ASM_FLUX_RISCV_MPK_H

#define FLUX_MPK_KERNEL_PKEY 1
#define FLUX_MPK_APP_PKEY 2
#define FLUX_MPK_SHARED_PKEY 3

#if !defined(__ASSEMBLY__) && !defined(__ASSEMBLER__)
struct flux_mpk_cmp64 {
	unsigned long address;
	unsigned long lhs;
	unsigned int length;
};
#endif

#endif /* _UAPI_ASM_FLUX_RISCV_MPK_H */
