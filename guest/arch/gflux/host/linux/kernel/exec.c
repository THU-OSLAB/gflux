// SPDX-License-Identifier: GPL-2.0
#include <linux/binfmts.h>
#include <linux/entry-common.h>
#include <linux/mm.h>
#include <asm/host_mm.h>
#include <asm/syscall.h>
#include <asm/vdso.h>

int arch_setup_additional_pages(struct linux_binprm *bprm, int uses_interp)
{
	struct mm_struct *mm = current->mm;
	int ret;

	/*
	 * setup_arg_pages has moved Linux's validated argument PTEs. Their new
	 * stack VMA needs a host reservation before create_elf_tables touches it.
	 */
	mmap_write_lock(mm);
	ret = gflux_host_mm_reserve_alias_range(
		bprm->vma->vm_start, bprm->vma->vm_end - bprm->vma->vm_start,
		false);
	mmap_write_unlock(mm);
	if (ret)
		return ret;

	return gflux_map_vdso(mm);
}

/* Bootstrap enters once from runtime setup, with the initial IRQ mask still clear. */
long gflux_kernel_exec(const char *path, char **argv, char **envp)
{
	long ret;

	arch_enter_from_user_mode(NULL);
	local_irq_enable();
	ret = kernel_execve(path, (const char *const *)argv,
			    (const char *const *)envp);
	if (ret)
		return ret;
	syscall_exit_to_user_mode(current_pt_regs());
	syscall_ret_to_user(current_pt_regs());
	__builtin_unreachable();
}
