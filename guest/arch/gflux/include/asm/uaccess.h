/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_UACCESS_H
#define _ASM_GFLUX_UACCESS_H

/*
 * User space memory access functions
 */
#include <linux/compiler.h>
#include <linux/lockdep.h>
#include <linux/kasan-checks.h>
#include <linux/sched.h>
#include <asm/cpufeatures.h>
#include <asm/asm.h>
#define GFLUX_USER_ACCESS_LIMIT 0x0000800000000000UL

__must_check unsigned long raw_copy_from_user(void *dst, const void __user *src,
					     unsigned long size);
#define raw_copy_from_user raw_copy_from_user
__must_check unsigned long raw_copy_to_user(void __user *dst, const void *src,
					   unsigned long size);
__must_check unsigned long __clear_user(void __user *addr, unsigned long size);
#define __clear_user __clear_user

/* Kernel and bootstrap pointers name memory in the host address space. */
static __always_inline unsigned long gflux_copy_host(void *dst, const void *src,
						     unsigned long size)
{
	asm volatile("1: rep movsb\n\t"
		     "2:\n\t" _ASM_EXTABLE_UA(1b, 2b)
		     : "+c"(size), "+D"(dst), "+S"(src), ASM_CALL_CONSTRAINT
		     : : "memory");
	return size;
}

#define __get_kernel_nofault(dst, src, type, label) \
	do { if (gflux_copy_host(dst, src, sizeof(type))) goto label; } while (0)
#define __put_kernel_nofault(dst, src, type, label) \
	do { if (gflux_copy_host(dst, src, sizeof(type))) goto label; } while (0)

#define __access_ok gflux_access_ok
static __always_inline int gflux_access_ok(const void __user *ptr,
					  unsigned long size)
{
	unsigned long addr = (unsigned long)ptr;
	unsigned long limit = unlikely(current->thread.host_uaccess) ?
			      GFLUX_USER_ACCESS_LIMIT : TASK_SIZE;

	if (size > limit || addr > limit - size)
		return 0;
	return !size || addr >= PAGE_SIZE;
}

static __always_inline int __get_user_fn(size_t size, const void __user *from,
					 void *to)
{
	BUILD_BUG_ON(!__builtin_constant_p(size));

	if (raw_copy_from_user(to, from, size)) {
		__builtin_memset(to, 0, size);
		return -EFAULT;
	}
	return 0;
}
#define __get_user_fn(sz, u, k) __get_user_fn(sz, u, k)

static __always_inline int __put_user_fn(size_t size, void __user *to,
					 void *from)
{
	BUILD_BUG_ON(!__builtin_constant_p(size));

	return raw_copy_to_user(to, from, size) ? -EFAULT : 0;
}
#define __put_user_fn(sz, u, k) __put_user_fn(sz, u, k)

#define INLINE_COPY_FROM_USER
#define INLINE_COPY_TO_USER

#include <asm-generic/uaccess.h>

#endif
