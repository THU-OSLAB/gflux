/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_UACCESS_H
#define _ASM_GFLUX_HOST_UACCESS_H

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
