// SPDX-License-Identifier: GPL-2.0
/* ELF core dump register capture, shared by both host implementations. */
#include <linux/elfcore.h>
#include <linux/kernel.h>
#include <linux/preempt.h>
#include <linux/sched.h>
#include <linux/sched/task_stack.h>

#include <asm/elf.h>
#include <asm/fpu.h>
#include <asm/processor.h>

int gflux_elf_core_copy_task_regs(struct task_struct *task, elf_gregset_t *regs)
{
	gflux_elf_core_copy_regs(*regs, task_pt_regs(task));
	(*regs)[21] = gflux_task_fsbase(task);
	return 1;
}

int elf_core_copy_task_fpregs(struct task_struct *task, elf_fpregset_t *fp)
{
	if (task == current && !test_thread_flag(TIF_NEED_FPU_LOAD)) {
		preempt_disable();
		save_xstate_full(task_xstate(task));
		preempt_enable();
	}
	memcpy(fp, task_xstate(task), sizeof(*fp));
	return 1;
}
