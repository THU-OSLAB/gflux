/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_UACCESS_H
#define _ASM_GFLUX_UACCESS_H

#include <asm/mpk_uaccess.h>
#include <asm/processor.h>

/*
 * The begin helpers receive a maximum range, not necessarily the bytes that
 * will be touched. strnlen_user(), for example, passes the remainder of the
 * user address space and then probes one word at a time. Applying the MPK map
 * policy to that theoretical maximum rejects valid short strings whenever a
 * protected base mapping exists later in the address space.
 *
 * Keep the coarse begin check to address validity. Every unsafe operation
 * below still reaches __get_user(), __put_user(), or raw_copy_*_user(), which
 * applies gflux_mpk_uaccess_ok() to the exact bytes actually accessed.
 */
#define user_access_begin(ptr, len) __access_ok((ptr), (len))
#define user_access_end() do { } while (0)
#define user_read_access_begin(ptr, len) __access_ok((ptr), (len))
#define user_read_access_end() do { } while (0)
#define user_write_access_begin(ptr, len) __access_ok((ptr), (len))
#define user_write_access_end() do { } while (0)
#define unsafe_op_wrap(op, err) do { if (unlikely(op)) goto err; } while (0)
#define unsafe_get_user(x, p, e) unsafe_op_wrap(__get_user(x, p), e)
#define unsafe_put_user(x, p, e) unsafe_op_wrap(__put_user(x, p), e)
#define unsafe_copy_to_user(d, s, l, e) \
	unsafe_op_wrap(__copy_to_user(d, s, l), e)
#define unsafe_copy_from_user(d, s, l, e) \
	unsafe_op_wrap(__copy_from_user(d, s, l), e)
static inline unsigned long user_access_save(void)
{
	return 0UL;
}

static inline void user_access_restore(unsigned long flags)
{
}

/* SPDX-License-Identifier: GPL-2.0 */

/*
 * User space memory access functions
 */
#include <linux/compiler.h>
#include <linux/lockdep.h>
#include <linux/kasan-checks.h>

#include <asm/cpufeatures.h>
#include <asm/asm.h>
#include <asm/mpk_uaccess.h>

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
	struct gflux_uaccess_guard guard;
	unsigned long left;

	if (!gflux_uaccess_begin(src, size, &guard))
		return size;
	left = copy_user_generic(dst, (__force void *)src, size);
	gflux_uaccess_end(&guard);
	return unlikely(left) ? gflux_uaccess_retry(dst + size - left,
		(__force void __user *)src + size - left, left, GFLUX_UACCESS_READ) : 0;
}

static __always_inline __must_check unsigned long
raw_copy_to_user(void __user *dst, const void *src, unsigned long size)
{
	struct gflux_uaccess_guard guard;
	unsigned long left;

	if (!gflux_uaccess_begin(dst, size, &guard))
		return size;
	left = copy_user_generic((__force void *)dst, src, size);
	gflux_uaccess_end(&guard);
	return unlikely(left) ? gflux_uaccess_retry((void *)src + size - left,
		dst + size - left, left, GFLUX_UACCESS_WRITE) : 0;
}

/*
 * Zero Userspace.
 */

static __always_inline __must_check unsigned long
gflux_clear_user_generic(void __user *addr, unsigned long size)
{
	/* Keep the faultable memory write inside its admitted reader lifetime. */
	asm volatile("1:\n\t"
		     "rep stosb\n\t"
		     "2:\n\t" _ASM_EXTABLE_UA(1b, 2b)
		     : "+c"(size), "+D"(addr), ASM_CALL_CONSTRAINT
		     : "a"(0) : "memory");
	return size;
}

static __always_inline __must_check unsigned long
__clear_user(void __user *addr, unsigned long size)
{
	struct gflux_uaccess_guard guard;
	unsigned long left;

	if (!gflux_uaccess_begin(addr, size, &guard))
		return size;
	left = gflux_clear_user_generic(addr, size);
	gflux_uaccess_end(&guard);
	return unlikely(left) ? gflux_uaccess_retry(NULL,
		addr + size - left, left, GFLUX_UACCESS_CLEAR) : 0;
}
#define __clear_user __clear_user

/* CONFIG_UACCESS_MEMCPY */

#include <asm/unaligned.h>

static __always_inline int gflux_access_ok(const void __user *ptr,
					  unsigned long size)
{
	unsigned long addr = (unsigned long)ptr;
	unsigned long limit = TASK_SIZE;

	if (size > limit || addr > limit - size)
		return 0;
	if (!size)
		return 1;

	/*
	 * VMA and MPK checks belong to the exact copy operation. This coarse
	 * check excludes kernel PGD slots and the low guard page even before
	 * a process has populated its VMAs.
	 */
	if (addr < PAGE_SIZE)
		return 0;

	return 1;
}
#define __access_ok gflux_access_ok

static __always_inline int __get_user_fn(size_t size, const void __user *from,
					 void *to)
{
	BUILD_BUG_ON(!__builtin_constant_p(size));

#ifdef CONFIG_GFLUX_MPK
	if (unlikely(!gflux_mpk_uaccess_ok(from, size)))
		return -EFAULT;
#endif
	return raw_copy_from_user(to, from, size) ? -EFAULT : 0;
}
#define __get_user_fn(sz, u, k) __get_user_fn(sz, u, k)

static __always_inline int __put_user_fn(size_t size, void __user *to,
					 void *from)
{
	BUILD_BUG_ON(!__builtin_constant_p(size));

#ifdef CONFIG_GFLUX_MPK
	if (unlikely(!gflux_mpk_uaccess_ok(to, size)))
		return -EFAULT;
#endif
	return raw_copy_to_user(to, from, size) ? -EFAULT : 0;
}
#define __put_user_fn(sz, u, k) __put_user_fn(sz, u, k)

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

#define INLINE_COPY_FROM_USER
#define INLINE_COPY_TO_USER

#include <asm-generic/uaccess.h>

#endif
