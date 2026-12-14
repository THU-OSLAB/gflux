// SPDX-License-Identifier: GPL-2.0
#define COMPILE_OFFSETS
#include <linux/kbuild.h>
#include <linux/sched.h>
#include <gflux/linux/switcher.h>
#ifdef CONFIG_GFLUX_HOST_UOS
#include <gflux/uos/boot.h>
#endif

void asm_offsets(void);

void asm_offsets(void)
{
	OFFSET(TASK_thread_sp, task_struct, thread.sp);
	OFFSET(ST_kernel_gsbase, gflux_thread_state, kernel_gsbase);
#ifdef CONFIG_GFLUX_HOST_UOS
	OFFSET(BOOT_cpu_id, gflux_boot_info, cpu_id);
#endif
}
