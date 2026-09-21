/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_MPK_UACCESS_H
#define _ASM_GFLUX_MPK_UACCESS_H

#include <linux/types.h>

#ifdef CONFIG_GFLUX_MPK
int gflux_mpk_uaccess_init(void);
void gflux_mpk_uaccess_enter(void);
void gflux_mpk_uaccess_exit(void);
unsigned int gflux_mpk_uaccess_suspend(void);
void gflux_mpk_uaccess_resume(unsigned int depth);
void gflux_mpk_uaccess_reset(void);
bool gflux_mpk_uaccess_ok(const void __user *addr, unsigned long len);
bool gflux_mpk_uaccess_range_ok(const void __user *addr, unsigned long len);
#else
static inline int gflux_mpk_uaccess_init(void)
{
	return 0;
}

static inline bool gflux_mpk_uaccess_ok(const void __user *addr,
				       unsigned long len)
{
	return true;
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

static inline bool gflux_mpk_uaccess_range_ok(const void __user *addr,
					     unsigned long len)
{
	return true;
}
#endif

#endif /* _ASM_GFLUX_MPK_UACCESS_H */
