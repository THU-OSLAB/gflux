// SPDX-License-Identifier: GPL-2.0
#define COMPILE_OFFSETS
#include <linux/kbuild.h>
#include <linux/sched.h>
#include <gflux/switcher.h>

void asm_offsets(void);

void asm_offsets(void)
{
	OFFSET(TASK_thread_sp, task_struct, thread.sp);
	OFFSET(ST_kernel_gsbase, gflux_thread_state, kernel_gsbase);
}
