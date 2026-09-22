/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_MPK_UACCESS_H
#define _ASM_GFLUX_MPK_UACCESS_H

#include <linux/types.h>

#ifdef CONFIG_GFLUX_EXECUTABLE
struct mm_struct;
struct srcu_struct;
struct gflux_uaccess_guard {
	struct srcu_struct *srcu;
	int index;
};
int gflux_guest_uaccess_init(struct mm_struct *mm);
void gflux_guest_uaccess_destroy(struct mm_struct *mm);
void gflux_guest_uaccess_drain(struct mm_struct *mm);
bool gflux_guest_uaccess_begin(const void __user *addr, unsigned long len,
			      struct gflux_uaccess_guard *guard);
void gflux_guest_uaccess_end(struct gflux_uaccess_guard *guard);
enum gflux_uaccess_op {
	GFLUX_UACCESS_READ,
	GFLUX_UACCESS_WRITE,
	GFLUX_UACCESS_CLEAR,
};
unsigned long gflux_guest_uaccess_retry(void *kernel, void __user *user,
				      unsigned long len, enum gflux_uaccess_op op);
#endif

#if defined(CONFIG_GFLUX_MPK) || defined(CONFIG_GFLUX_EXECUTABLE)
bool gflux_mpk_uaccess_ok(const void __user *addr, unsigned long len);
bool gflux_mpk_uaccess_range_ok(const void __user *addr, unsigned long len);
#else
static inline bool gflux_mpk_uaccess_ok(const void __user *addr, unsigned long len)
{
	return true;
}
static inline bool gflux_mpk_uaccess_range_ok(const void __user *addr, unsigned long len)
{
	return true;
}
#endif

#ifdef CONFIG_GFLUX_MPK
int gflux_mpk_uaccess_init(void);
void gflux_mpk_uaccess_enter(void);
void gflux_mpk_uaccess_exit(void);
unsigned int gflux_mpk_uaccess_suspend(void);
void gflux_mpk_uaccess_resume(unsigned int depth);
void gflux_mpk_uaccess_reset(void);
#else
static inline int gflux_mpk_uaccess_init(void)
{
	return 0;
}

static inline void gflux_mpk_uaccess_enter(void)
{
}

static inline void gflux_mpk_uaccess_exit(void)
{
}

static inline unsigned int gflux_mpk_uaccess_suspend(void)
{
	return 0;
}

static inline void gflux_mpk_uaccess_resume(unsigned int depth)
{
}

static inline void gflux_mpk_uaccess_reset(void)
{
}

#endif

#endif /* _ASM_GFLUX_MPK_UACCESS_H */
