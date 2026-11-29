/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_MMU_CONTEXT_H
#define _ASM_GFLUX_HOST_MMU_CONTEXT_H

static inline void switch_mm(struct mm_struct *prev, struct mm_struct *next,
			     struct task_struct *tsk)
{
}

#endif /* _ASM_GFLUX_HOST_MMU_CONTEXT_H */
