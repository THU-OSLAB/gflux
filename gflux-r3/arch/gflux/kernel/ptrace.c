// SPDX-License-Identifier: GPL-2.0
/* x86-64 general registers, without exposing the private entry/return flags. */
#include <linux/elf.h>
#include <linux/ptrace.h>
#include <linux/regset.h>
#include <linux/sched/task_stack.h>

#include <asm/aspace.h>
#include <asm/processor-flags.h>
#include <asm/processor.h>

static void get_regs(struct task_struct *task, elf_gregset_t values)
{
	gflux_elf_core_copy_regs(values, task_pt_regs(task));
	values[21] = task->thread.fsbase;
}

static int general_get(struct task_struct *task, const struct user_regset *regset,
		       struct membuf to)
{
	elf_gregset_t values;

	get_regs(task, values);
	return membuf_write(&to, values, sizeof(values));
}

static int general_set(struct task_struct *task, const struct user_regset *regset,
		       unsigned int pos, unsigned int count,
		       const void *kbuf, const void __user *ubuf)
{
	struct pt_regs *regs = task_pt_regs(task);
	const unsigned long flags_mask = X86_EFLAGS_CF | X86_EFLAGS_PF |
		X86_EFLAGS_AF | X86_EFLAGS_ZF | X86_EFLAGS_SF | X86_EFLAGS_DF |
		X86_EFLAGS_OF | X86_EFLAGS_RF | X86_EFLAGS_AC;
	elf_gregset_t values;
	int ret;

	get_regs(task, values);
	ret = user_regset_copyin(&pos, &count, &kbuf, &ubuf, values, 0, sizeof(values));
	if (ret)
		return ret;
	/* No segment switching, GS ownership transfer or single-step support.
	 * Validate the complete temporary view before changing any task state.
	 */
	if (values[17] != 0x33 || values[20] != 0x2b ||
	    values[22] || values[23] || values[24] || values[25] || values[26] ||
	    !gflux_data_range_valid(values[16], 1) ||
	    !gflux_data_range_valid(values[19], 1) ||
	    (values[21] && !gflux_data_range_valid(values[21], 1)) ||
	    ((values[18] ^ regs->eflags) & ~flags_mask))
		return -EIO;
	/* The private frame places ax after di, unlike x86-64 NT_PRSTATUS.
	 * CALL-gate argument registers keep their original C ABI; the generic
	 * syscall-info accessor separately exposes all six Linux arguments.
	 */
	regs->r15 = values[0]; regs->r14 = values[1]; regs->r13 = values[2];
	regs->r12 = values[3]; regs->bp = values[4]; regs->bx = values[5];
	regs->r11 = values[6]; regs->r10 = values[7]; regs->r9 = values[8];
	regs->r8 = values[9]; regs->ax = values[10]; regs->cx = values[11];
	regs->dx = values[12]; regs->si = values[13]; regs->di = values[14];
	regs->orig_ax = values[15];
	regs->ip = values[16];
	regs->eflags = (regs->eflags & ~flags_mask) | (values[18] & flags_mask);
	regs->sp = values[19];
	task->thread.fsbase = values[21];
	return 0;
}

static const struct user_regset general_regsets[] = {
	{
		.core_note_type = NT_PRSTATUS,
		.n = sizeof(elf_gregset_t) / sizeof(unsigned long),
		.size = sizeof(unsigned long),
		.align = sizeof(unsigned long),
		.regset_get = general_get,
		.set = general_set,
	},
};

static const struct user_regset_view native_view = {
	.name = "x86_64", .e_machine = EM_X86_64,
	.regsets = general_regsets, .n = ARRAY_SIZE(general_regsets),
};

const struct user_regset_view *task_user_regset_view(struct task_struct *task)
{
	return &native_view;
}

long arch_ptrace(struct task_struct *child, long request,
		 unsigned long addr, unsigned long data)
{
	switch (request) {
	case PTRACE_PEEKTEXT:
	case PTRACE_PEEKDATA:
	case PTRACE_POKETEXT:
	case PTRACE_POKEDATA:
		/* Runtime reservations are outside the tracee's application data
		 * domain, even when Linux carries a special VMA for the CALL ABI.
		 * Check the entire word, including unaligned cross-boundary reads.
		 */
		if (!gflux_data_range_valid(addr, sizeof(unsigned long)))
			return -EIO;
		return ptrace_request(child, request, addr, data);
	case PTRACE_GETREGS:
		return copy_regset_to_user(child, &native_view, 0, 0,
					   sizeof(elf_gregset_t), (void __user *)data);
	case PTRACE_SETREGS:
		return copy_regset_from_user(child, &native_view, 0, 0,
					     sizeof(elf_gregset_t), (void __user *)data);
	default:
		return ptrace_request(child, request, addr, data);
	}
}
