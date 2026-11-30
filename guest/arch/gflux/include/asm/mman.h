/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_MMAN_H
#define _ASM_GFLUX_MMAN_H

#include <uapi/asm/mman.h>

#if !defined(__ASSEMBLY__) && !defined(BUILD_VDSO)
#include <linux/mm.h>

/* mmap and mprotect must only promise access the application PTE can grant. */
static inline bool arch_validate_flags(vm_flags_t flags)
{
	return (flags & (VM_WRITE | VM_EXEC)) != (VM_WRITE | VM_EXEC);
}
#define arch_validate_flags arch_validate_flags
#endif

#endif /* _ASM_GFLUX_MMAN_H */
