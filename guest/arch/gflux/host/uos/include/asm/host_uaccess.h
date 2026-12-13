/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_UACCESS_H
#define _ASM_GFLUX_HOST_UACCESS_H

#include <asm/processor.h>

static __always_inline __must_check unsigned long
__clear_user(void __user *addr, unsigned long size)
{
	asm volatile("1:\n\t"
		     "rep stosb\n\t"
		     "2:\n\t" _ASM_EXTABLE_UA(1b, 2b)
		     : "+c"(size), "+D"(addr), ASM_CALL_CONSTRAINT
		     : "a"(0) : "memory");
	return size;
}

#define __clear_user __clear_user

#define GFLUX_USER_ACCESS_LIMIT TASK_SIZE

/* Like x86's kernel-nofault helpers, keep every access in the exception
 * table. Reuse our exact-width load/store primitive without user-VMA checks;
 * callers disable page faults and a missing mapping must return -EFAULT.
 */
#define __get_kernel_nofault(dst, src, type, err_label)             \
	do {                                                        \
		if (copy_user_generic((dst), (src), sizeof(type)))    \
			goto err_label;                              \
	} while (0)

#define __put_kernel_nofault(dst, src, type, err_label)             \
	__get_kernel_nofault(dst, src, type, err_label)

#endif /* _ASM_GFLUX_HOST_UACCESS_H */
