// SPDX-License-Identifier: GPL-2.0
#include <linux/binfmts.h>
#include <linux/entry-common.h>
#include <linux/mm.h>
#include <gflux/linux/guest_image.h>
#include <asm/host_ops.h>
#include <asm/hostfs.h>
#include <asm/syscall.h>
#include <asm/vdso.h>

int arch_setup_additional_pages(struct linux_binprm *bprm, int uses_interp)
{
	return gflux_map_vdso(current->mm);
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
	gflux_hostfs_seal();
	/* The bootstrap's host code ends here; the task runs its new program. */
	gflux_host_code_leave(true);
	syscall_exit_to_user_mode(current_pt_regs());
	syscall_ret_to_user(current_pt_regs());
	__builtin_unreachable();
}
