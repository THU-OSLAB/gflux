// SPDX-License-Identifier: GPL-2.0
/* Task-owned FPU lifecycle, shared by IRQ, exception and syscall entries. */
#include <linux/sched.h>
#include <linux/sched/task_stack.h>
#include <linux/preempt.h>
#include <asm/x86/fpu.h>

void kernel_fpu_begin(void)
{
	preempt_disable();

	if (!test_thread_flag(TIF_NEED_FPU_LOAD) &&
	    test_thread_flag(TIF_USER)) {
		save_xstate_full(task_xstate(current));
		set_thread_flag(TIF_NEED_FPU_LOAD);
	}
}

void kernel_fpu_end(void)
{
	preempt_enable();
}

int copy_fpstate(struct task_struct *p)
{
	struct xregs_state *child_xstate = task_xstate(p);
	struct xregs_state *current_xstate = task_xstate(current);

	/* Eager entry saves must survive fork's kernel work and scheduling. */
	if (!test_thread_flag(TIF_NEED_FPU_LOAD)) {
		save_xstate_full(current_xstate);
		set_thread_flag(TIF_NEED_FPU_LOAD);
	}
	memcpy(child_xstate, current_xstate, gflux_xstate_copy_size);
	set_tsk_thread_flag(p, TIF_NEED_FPU_LOAD);
	return 0;
}
