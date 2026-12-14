/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_GFLUX_HOST_ENTRY_H
#define _ASM_GFLUX_HOST_ENTRY_H

#include <linux/thread_info.h>
#include <asm/current.h>
#include <asm/fpu.h>
#include <asm/processor.h>
#include <asm/smp.h>

struct gflux_host_info;
int gflux_start_kernel(const struct gflux_host_info *host, const char *cmd_line,
		       unsigned int cpu, void *frame);
extern void *gflux_host_frame[];
void __noreturn gflux_return_to_host(void *frame);

bool gflux_host_code_enter(void);
void gflux_host_code_leave(bool entered);
void gflux_print(const char *str, unsigned int len);

void syscall_ret_to_env(struct pt_regs *regs);

static __always_inline void gflux_restore_user_fpstate(unsigned long ti_work)
{
	if (unlikely(ti_work & (1 << TIF_NEED_FPU_LOAD))) {
		if (unlikely(restore_xstate(task_xstate(current)))) {
			memcpy(task_xstate(current), &init_task_xstate, PAGE_SIZE);
			WARN_ON_ONCE(restore_xstate(task_xstate(current)));
		}
		clear_thread_flag(TIF_NEED_FPU_LOAD);
	}
}

static inline void arch_exit_to_user_mode_prepare(struct pt_regs *regs,
						  unsigned long ti_work)
{
	gflux_restore_user_fpstate(ti_work);
}
#define arch_exit_to_user_mode_prepare arch_exit_to_user_mode_prepare

DECLARE_PER_CPU(bool, gflux_host_tsc_disabled);

static inline void arch_exit_to_user_mode(void)
{
	if (unlikely(test_thread_flag(TIF_NOTSC)))
		gflux_tsc_restore_user_mode(true);
	this_cpu_write(tls_pcpu.in_kernel, false);
}
#define arch_exit_to_user_mode arch_exit_to_user_mode

static inline void arch_enter_from_user_mode(struct pt_regs *regs)
{
	this_cpu_write(tls_pcpu.in_kernel, true);
	if (unlikely(this_cpu_read(gflux_host_tsc_disabled)))
		gflux_tsc_enter_kernel_mode();
}
#define arch_enter_from_user_mode arch_enter_from_user_mode

#endif /* _ASM_GFLUX_HOST_ENTRY_H */
