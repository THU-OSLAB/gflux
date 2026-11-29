/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_TASK_API_H
#define _ASM_GFLUX_TASK_API_H
struct mm_struct;
struct task_struct;
void gflux_init_dumpable(struct mm_struct *mm);
void gflux_init_mm_cid(struct task_struct *task);
#endif
