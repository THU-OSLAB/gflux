/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_GFLUX_HOST_ENTRY_H
#define _ASM_GFLUX_HOST_ENTRY_H

#include <linux/thread_info.h>
#include <asm/current.h>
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

DECLARE_PER_CPU(bool, gflux_host_tsc_disabled);

static inline void arch_exit_to_user_mode(void)
{
	if (unlikely(test_thread_flag(TIF_NOTSC)))
		gflux_tsc_restore_user_mode(true);
}
#define arch_exit_to_user_mode arch_exit_to_user_mode

static inline void arch_enter_from_user_mode(struct pt_regs *regs)
{
	if (unlikely(this_cpu_read(gflux_host_tsc_disabled)))
		gflux_tsc_enter_kernel_mode();
}
#define arch_enter_from_user_mode arch_enter_from_user_mode

#endif /* _ASM_GFLUX_HOST_ENTRY_H */
