// SPDX-License-Identifier: GPL-2.0
/* Linux binfmt_elf owns the image and hardware mappings. gFlux validates
 * executable bytes before Linux enters the application.
 */
#include <linux/binfmts.h>
#include <linux/elf.h>
#include <linux/entry-common.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/sched/task_stack.h>
#include <linux/syscalls.h>

#include <asm/aspace.h>
#include <asm/boot_profile.h>
#include <asm/exec_image.h>
#include <asm/return.h>
#include <asm/rewrite.h>
#include <asm/proc_maps.h>
#include <asm/syscalls.h>
#include <asm/vdso.h>
#include <asm/syscall.h>
#include <asm/fpu.h>

int arch_setup_additional_pages(struct linux_binprm *bprm, int uses_interp)
{
	struct mm_struct *mm = current->mm;
	unsigned long cursor = 0;
	int ret;

	/* setup_arg_pages moved the argument PTEs. Check the final stack against
	 * the native application layout before create_elf_tables touches it.
	 */
	mmap_write_lock(mm);
	ret = gflux_range_valid(bprm->vma->vm_start,
				bprm->vma->vm_end - bprm->vma->vm_start) ? 0 : -EINVAL;
	mmap_write_unlock(mm);
	if (ret)
		return ret;

	/* No application thread can execute this new mm until exec completes.
	 * Snapshot each interval before mprotect, which may split/merge VMAs.
	 */
	gflux_boot_mark("exec.vmas.begin");
	for (;;) {
		struct vm_area_struct *vma;
		unsigned long start, end, prot;

		mmap_read_lock(mm);
		vma = find_vma(mm, cursor);
		if (!vma) {
			mmap_read_unlock(mm);
			gflux_boot_mark("exec.vmas.end");
			ret = gflux_map_vdso(mm);
			gflux_boot_mark("exec.vdso.end");
			if (!ret)
				ret = gflux_map_runtime(mm);
			gflux_boot_mark("exec.runtime.end");
			if (!ret)
				ret = gflux_return_alloc(current);
			gflux_boot_mark("exec.return.end");
			return ret;
		}
		start = vma->vm_start;
		end = vma->vm_end;
		prot = vma->vm_flags & (VM_READ | VM_WRITE | VM_EXEC);
		mmap_read_unlock(mm);
		if (prot & PROT_EXEC) {
			gflux_boot_mark("exec.image.begin");
			mutex_lock(&mm->context.rewrite_mutex);
			ret = gflux_exec_image_prepare_exec(start, end - start);
			mutex_unlock(&mm->context.rewrite_mutex);
			gflux_boot_mark("exec.image.end");
			if (!ret)
				ret = gflux_exec_mprotect(start, end - start, prot);
			gflux_boot_mark("exec.protect.end");
			if (ret < 0)
				return ret;
		}
		cursor = end;
	}
}

#ifdef CONFIG_COREDUMP
int gflux_elf_core_copy_task_regs(struct task_struct *task, elf_gregset_t *regs)
{
	gflux_elf_core_copy_regs(*regs, task_pt_regs(task));
	(*regs)[21] = task->thread.fsbase;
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
#endif
