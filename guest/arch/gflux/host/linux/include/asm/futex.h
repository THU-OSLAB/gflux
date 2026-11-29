/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_LINUX_FUTEX_H
#define _ASM_GFLUX_LINUX_FUTEX_H

#include <linux/types.h>

int arch_futex_atomic_op_inuser(int op, int oparg, int *old, u32 __user *addr);
int futex_atomic_cmpxchg_inatomic(u32 *prev, u32 __user *addr, u32 old, u32 new);

#endif
