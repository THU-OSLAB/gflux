/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GFLUX_HOST_FPU_H
#define _ASM_GFLUX_HOST_FPU_H

#define XSAVEOPT ".byte " REX_PREFIX "0x0f,0xae,0x37"

struct task_struct;
struct cpuinfo_x86;
void gflux_fpu_init_cpu(struct cpuinfo_x86 *cpu);
int copy_fpstate(struct task_struct *task);
void gflux_fpu_save(struct task_struct *task);
void gflux_save_task_xstate(struct task_struct *task);
void gflux_save_call_fp_control(struct task_struct *task);

#endif /* _ASM_GFLUX_HOST_FPU_H */
