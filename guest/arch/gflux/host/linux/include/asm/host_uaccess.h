/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_UACCESS_H
#define _ASM_GFLUX_HOST_UACCESS_H

static __always_inline __must_check unsigned long
__clear_user(void __user *addr, unsigned long size)
{
	/*
	 * No memory constraint because it doesn't change any memory gcc
	 * knows about.
	 */
	asm volatile("1:\n\t"
		     "rep stosb\n\t"
		     "2:\n\t" _ASM_EXTABLE_UA(1b, 2b)
		     : "+c"(size), "+D"(addr), ASM_CALL_CONSTRAINT
		     : "a"(0));

	return size;
}
#define __clear_user __clear_user

#define GFLUX_USER_ACCESS_LIMIT 0x0000800000000000UL

#include <linux/unaligned.h>

#define __get_kernel_nofault(dst, src, type, err_label)                     \
	do {                                                                \
		*((type *)dst) = get_unaligned((type *)(src));              \
		if (0) /* make sure the label looks used to the compiler */ \
			goto err_label;                                     \
	} while (0)

#define __put_kernel_nofault(dst, src, type, err_label)                     \
	do {                                                                \
		put_unaligned(*((type *)src), (type *)(dst));               \
		if (0) /* make sure the label looks used to the compiler */ \
			goto err_label;                                     \
	} while (0)

#endif /* _ASM_GFLUX_HOST_UACCESS_H */
