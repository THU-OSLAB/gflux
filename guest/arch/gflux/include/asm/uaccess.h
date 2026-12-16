/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_UACCESS_H
#define _ASM_GFLUX_UACCESS_H

/*
 * User space memory access functions
 */
#include <linux/compiler.h>
#include <linux/lockdep.h>
#include <linux/kasan-checks.h>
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

#ifndef raw_copy_from_user

/*
 * Copy To/From Userspace
 */

/*
 * A fixed-width user access needs one load and one store, not a REP setup.
 * Protect both instructions: either direction can touch the user pointer.
 * Leave RCX at the original size on fault and clear it only after the store,
 * preserving raw_copy_*_user's uncopied-byte result without widening access.
 */
#define GFLUX_COPY_USER_SCALAR(insn, reg)                                  \
	asm volatile("1: " insn " (%%rsi), %%" reg "\n\t"                 \
		     "2: " insn " %%" reg ", (%%rdi)\n\t"                 \
		     "xor %%ecx, %%ecx\n\t"                                 \
		     "3:\n\t" _ASM_EXTABLE_UA(1b, 3b)                         \
		     _ASM_EXTABLE_UA(2b, 3b)                                 \
		     : "+c"(len), ASM_CALL_CONSTRAINT                        \
		     : "D"(to), "S"(from)                                   \
		     : "memory", "rax", "cc")

static __always_inline __must_check unsigned long
copy_user_generic(void *to, const void *from, unsigned long len)
{
	if (__builtin_constant_p(len)) {
		switch (len) {
		case 0:
			return 0;
		case 1:
			GFLUX_COPY_USER_SCALAR("movb", "al");
			return len;
		case 2:
			GFLUX_COPY_USER_SCALAR("movw", "ax");
			return len;
		case 4:
			GFLUX_COPY_USER_SCALAR("movl", "eax");
			return len;
		case 8:
			GFLUX_COPY_USER_SCALAR("movq", "rax");
			return len;
		}
	}

	asm volatile("1:\n\t"
		     "rep movsb\n\t"
		     "2:\n\t" _ASM_EXTABLE_UA(1b, 2b)
		     : "+c"(len), "+D"(to), "+S"(from), ASM_CALL_CONSTRAINT
		     :
		     : "memory", "rax");
	return len;
}
#undef GFLUX_COPY_USER_SCALAR

static __always_inline __must_check unsigned long
raw_copy_from_user(void *dst, const void __user *src, unsigned long size)
{
	return copy_user_generic(dst, (__force void *)src, size);
}

static __always_inline __must_check unsigned long
raw_copy_to_user(void __user *dst, const void *src, unsigned long size)
{
	return copy_user_generic((__force void *)dst, src, size);
}

#endif /* raw_copy_from_user */

#define __access_ok gflux_access_ok
static __always_inline int gflux_access_ok(const void __user *ptr,
					  unsigned long size)
{
	unsigned long addr = (unsigned long)ptr;
	unsigned long limit = GFLUX_USER_ACCESS_LIMIT;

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
