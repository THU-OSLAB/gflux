/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_FPU_H
#define _ASM_GFLUX_HOST_FPU_H

struct task_struct;

/*
 * Store the application FPU state still live in the registers. Needed before
 * guest code that clobbers them: a task switch and calls into host code.
 */
void gflux_fpu_save(struct task_struct *task);

#endif /* _ASM_GFLUX_HOST_FPU_H */
