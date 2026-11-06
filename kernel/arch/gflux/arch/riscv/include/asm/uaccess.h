/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_UACCESS_H
#define _ASM_FLUX_RISCV_UACCESS_H

#include <linux/compiler.h>
#include <linux/errno.h>
#include <asm/asm-extable.h>
#include <asm/mpk_uaccess.h>
#include <asm/processor.h>

unsigned long flux_copy_user(void *to, const void *from, unsigned long size);
unsigned long flux_clear_user(void *to, unsigned long size);

static inline bool flux_arch_uaccess_range_ok(unsigned long start,
					      unsigned long end)
{
	return start >= VMALLOC_END || end <= VMALLOC_START;
}

static inline bool flux_access_ok(const void __user *ptr, unsigned long size)
{
	unsigned long addr = (unsigned long)ptr;
	unsigned long limit = FLUX_RISCV_HOST_END;

	/* Env calls also pass native Sv39 host pointers, outside TASK_SIZE. */
	return size <= limit && addr <= limit - size &&
	       (!size || addr >= PAGE_SIZE);
}
#define __access_ok flux_access_ok

static inline unsigned long
raw_copy_from_user(void *to, const void __user *from, unsigned long size)
{
	if (unlikely(!flux_mpk_uaccess_ok(from, size)))
		return size;
	return flux_copy_user(to, from, size);
}

static inline unsigned long raw_copy_to_user(void __user *to, const void *from,
					     unsigned long size)
{
	if (unlikely(!flux_mpk_uaccess_ok(to, size)))
		return size;
	return flux_copy_user(to, from, size);
}

static inline unsigned long __clear_user(void __user *to, unsigned long size)
{
	if (unlikely(!flux_mpk_uaccess_ok(to, size)))
		return size;
	return flux_clear_user(to, size);
}
#define __clear_user __clear_user

#define __get_kernel_nofault(dst, src, type, err_label)     \
	do {                                                \
		if (flux_copy_user(dst, src, sizeof(type))) \
			goto err_label;                     \
	} while (0)
#define __put_kernel_nofault(dst, src, type, err_label)     \
	do {                                                \
		if (flux_copy_user(dst, src, sizeof(type))) \
			goto err_label;                     \
	} while (0)

static inline void __enable_user_access(void)
{
}

static inline void __disable_user_access(void)
{
}

#include <asm-generic/uaccess.h>

#endif /* _ASM_FLUX_RISCV_UACCESS_H */
