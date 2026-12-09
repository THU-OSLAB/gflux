// SPDX-License-Identifier: GPL-2.0
/* Install the vDSO during ELF exec. */
#include <linux/binfmts.h>
#include <linux/elf.h>
#include <linux/entry-common.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/sched/task_stack.h>
#include <linux/syscalls.h>

#include <asm/aspace.h>
#include <asm/syscall.h>
#include <asm/syscalls.h>
#include <asm/vdso.h>

int arch_setup_additional_pages(struct linux_binprm *bprm, int uses_interp)
{
	struct mm_struct *mm = current->mm;
	int ret;

	/* setup_arg_pages moved the argument PTEs. Check the final stack against
	 * the application layout before create_elf_tables touches it.
	 */
	mmap_write_lock(mm);
	ret = gflux_range_valid(bprm->vma->vm_start,
				bprm->vma->vm_end - bprm->vma->vm_start) ? 0 : -EINVAL;
	mmap_write_unlock(mm);
	if (ret)
		return ret;

	/* No application thread can execute this new mm until exec completes. */
	return gflux_map_vdso(mm);
}
