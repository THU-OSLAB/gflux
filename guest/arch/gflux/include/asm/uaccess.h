/* SPDX-License-Identifier: GPL-2.0 */
/* Guest user accesses use guest address ranges and exception handling, not upstream SMAP. */
#ifndef _ASM_GFLUX_UACCESS_H
#define _ASM_GFLUX_UACCESS_H

#ifndef CONFIG_GFLUX_HOST_LINUX
#include <asm/processor.h>

/*
 * The begin helpers receive a maximum range, not necessarily the bytes that
 * will be touched. strnlen_user(), for example, passes the remainder of the
 * user address space and then probes one word at a time, so the coarse check
 * only validates the address range.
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
#endif
/*
 * User space memory access functions
 */
#include <linux/compiler.h>
#include <linux/lockdep.h>
#include <linux/kasan-checks.h>
#include <asm/cpufeatures.h>
#include <asm/asm.h>

/*
 * Copy To/From Userspace
 */

#ifdef CONFIG_GFLUX_HOST_LINUX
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
#else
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
#endif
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

/*
 * Zero Userspace.
 */

#ifdef CONFIG_GFLUX_HOST_LINUX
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

static inline bool gflux_arch_uaccess_range_ok(unsigned long start,
					      unsigned long end)
{
	return true;
}
#else
static __always_inline __must_check unsigned long
gflux_clear_user_generic(void __user *addr, unsigned long size)
{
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
	return gflux_clear_user_generic(addr, size);
}
#define __clear_user __clear_user
#endif
/* CONFIG_UACCESS_MEMCPY */

#include <linux/unaligned.h>

#ifdef CONFIG_GFLUX_HOST_LINUX
static __always_inline int gflux_access_ok(const void __user *ptr,
					  unsigned long size)
{
	unsigned long addr = (unsigned long)ptr;
	unsigned long limit = 0x0000800000000000UL;

	if (size > limit || addr > limit - size)
		return 0;
	if (!size)
		return 1;

	/*
	 * Keep gflux compatible with runtime/internal host C pointers and early
	 * gflux startup: a full gflux-VMA access_ok() rejects valid loader argv/env
	 * paths before user code is running.  Still reject the low guard page so
	 * NULL/0x1 bad-user-pointer tests fault before host alias mappings can turn
	 * them into EINVAL/EBADF.
	 */
	if (addr < PAGE_SIZE)
		return 0;

	return 1;
}
#define __access_ok gflux_access_ok
#else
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
	 * This coarse check excludes kernel PGD slots and the low guard page
	 * even before a process has populated its VMAs.
	 */
	if (addr < PAGE_SIZE)
		return 0;

	return 1;
}
#define __access_ok gflux_access_ok
#endif
static __always_inline int __get_user_fn(size_t size, const void __user *from,
					 void *to)
{
	BUILD_BUG_ON(!__builtin_constant_p(size));

	return raw_copy_from_user(to, from, size) ? -EFAULT : 0;
}
#define __get_user_fn(sz, u, k) __get_user_fn(sz, u, k)

static __always_inline int __put_user_fn(size_t size, void __user *to,
					 void *from)
{
	BUILD_BUG_ON(!__builtin_constant_p(size));

	return raw_copy_to_user(to, from, size) ? -EFAULT : 0;
}
#define __put_user_fn(sz, u, k) __put_user_fn(sz, u, k)

#ifdef CONFIG_GFLUX_HOST_LINUX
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
#else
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
#endif
#define INLINE_COPY_FROM_USER
#define INLINE_COPY_TO_USER

#include <asm-generic/uaccess.h>

#endif
