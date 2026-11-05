// SPDX-License-Identifier: GPL-2.0
#include <linux/entry-common.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/sched.h>
#include <linux/syscalls.h>
#include <linux/fcntl.h>
#include <linux/nospec.h>
#include <asm/unistd.h>
#include <asm/host_cpu.h>
#include <asm/syscall.h>
#define sys_rt_sigreturn sys_rt_sigreturn
#include <asm/syscalls.h>
#include <asm/processor.h>
#include <asm/host_ops.h>
#include <asm/irqflags.h>
#include <asm/mpk_uaccess.h>

asmlinkage long sys_rt_sigreturn(void);

asmlinkage long sys_flux_mremap(unsigned long, unsigned long, unsigned long,
				unsigned long, unsigned long);

typedef long (*syscall_fn)(long, ...);

#define sys_mmap sys_flux_mmap
#define sys_mprotect sys_flux_mprotect
#define sys_munmap sys_flux_munmap
#define sys_mremap sys_flux_mremap
#define sys_madvise sys_flux_madvise

#undef __SYSCALL
#define __SYSCALL(nr, call) [nr] = (syscall_fn)call,
static syscall_fn const syscall_table[__NR_syscalls] = {
	[0 ... __NR_syscalls - 1] = (syscall_fn)sys_ni_syscall,
#include <uapi/asm/unistd.h>
};
#undef sys_mmap
#undef sys_mprotect
#undef sys_munmap
#undef sys_mremap
#undef sys_madvise


/* Both assembly entries have already normalized the a7/a0-a5 syscall ABI. */
static __always_inline long dispatch(struct pt_regs *regs, long nr)
{
	unsigned long number = nr;

	if (number >= ARRAY_SIZE(syscall_table))
		return nr == -1 ? regs->a0 : -ENOSYS;
	number = array_index_nospec(number, ARRAY_SIZE(syscall_table));
	return syscall_table[number](regs->orig_a0, regs->a1, regs->a2, regs->a3,
				     regs->a4, regs->a5);
}

/* Env entry remains a trusted C packet on its existing stack. */
static void normalize_env_call(struct pt_regs *regs)
{
	regs->a7 = regs->a0;
	regs->a0 = regs->a1;
	regs->a1 = regs->a2;
	regs->a2 = regs->a3;
	regs->a3 = regs->a4;
	regs->a4 = regs->a5;
	regs->a5 = regs->a6;
}

static void complete_c_frame(struct pt_regs *regs)
{
	unsigned int i;

	/*
	 * Caller-saved FP values are unspecified across a C call. Never expose
	 * old kernel bytes when a slow exit builds a userspace signal frame.
	 */
	/* ft0-ft7, fa0-fa7, ft8-ft11 are caller-saved under LP64D. */
	for (i = 0; i < 8; i++)
		regs->fp.f[i] = 0;
	for (i = 10; i < 18; i++)
		regs->fp.f[i] = 0;
	for (i = 28; i < 32; i++)
		regs->fp.f[i] = 0;
}

/* Route context replacement and synchronous signal delivery before dispatch. */
static const u8 needs_full_frame[__NR_syscalls] = {
	[__NR_clone] = 1,
	[__NR_clone3] = 1,
	[__NR_execve] = 1,
	[__NR_execveat] = 1,
	[__NR_rt_sigreturn] = 1,
	[__NR_rt_sigprocmask] = 1,
	[__NR_kill] = 1,
	[__NR_tkill] = 1,
	[__NR_tgkill] = 1,
	[__NR_rt_sigqueueinfo] = 1,
	[__NR_rt_tgsigqueueinfo] = 1,
	[__NR_pidfd_send_signal] = 1,
};

/* Error/restart decoding does not belong on a successful syscall's path. */
static noinline bool error_needs_frame(long result)
{
	return result == -EINTR ||
	       (unsigned long)result + ERESTART_RESTARTBLOCK <=
		ERESTART_RESTARTBLOCK - ERESTARTSYS;
}

/* Full register entries already own a complete, normalized user image. */
static void syscall_full_entry(struct pt_regs *regs)
{
	struct task_struct *task = current;
	long nr;

	regs->orig_a0 = regs->a0;
	regs->a0 = -ENOSYS;
	regs->umode = 1;
	regs->cause = 0;
	task->thread.regs = regs;
	flux_mpk_uaccess_enter();
	nr = syscall_enter_from_user_mode(regs, regs->a7);
	regs->a0 = dispatch(regs, nr);
	syscall_exit_to_user_mode(regs);
	flux_mpk_uaccess_exit();
}

/* Two XLEN fields return in a0/a1 under the ordinary LP64D C ABI. */
struct flux_call_result {
	long value;
	unsigned long action;
};

static void prepare_c_packet(struct pt_regs *regs)
{
	if (regs->kind != FLUX_REG_CCALL_RAW)
		return;
	normalize_env_call(regs);
	regs->orig_a0 = regs->a0;
	regs->umode = 1;
	regs->cause = 0;
	regs->badaddr = 0;
	regs->kind = FLUX_REG_CCALL;
	regs->entry_phase = FLUX_GATE_RETURN;
	regs->in_kernel = false;
	regs->pkru = FLUX_MPK_KERNEL_PKRU;
	regs->pkprev = FLUX_MPK_APP_PKRU;
	/* C caller temporaries have no preserved value across this boundary. */
	regs->t0 = regs->t1 = regs->t2 = 0;
	regs->t3 = regs->t4 = regs->t5 = regs->t6 = 0;
	complete_c_frame(regs);
}

/*
 * Match the direct x86 path: pass arguments in C registers, dispatch once,
 * return the result in a0. No frame conversion or FP snapshot on this path.
 */
struct flux_call_result flux_riscv_syscall_fast(long nr, long a1, long a2,
		long a3, long a4, long a5, long a6, struct pt_regs *regs)
{
	struct task_struct *task = current;
	unsigned long number = nr;
	long result;

	task->thread.regs = regs;
	/* Entry work also applies to invalid syscall numbers. */
	if (unlikely(READ_ONCE(task_thread_info(task)->syscall_work) &
		     SYSCALL_WORK_ENTER))
		return (struct flux_call_result){ 0, FLUX_CALL_ENTER };
	if (unlikely(number >= ARRAY_SIZE(syscall_table)))
		return (struct flux_call_result){ -ENOSYS, FLUX_CALL_RETURN };
	number = array_index_nospec(number, ARRAY_SIZE(syscall_table));
	if (unlikely(needs_full_frame[number]))
		return (struct flux_call_result){ 0, FLUX_CALL_ENTER };

	regs->orig_a0 = a1;
	regs->umode = 1;
	arch_enter_from_user_mode(regs);
	instrumentation_begin();
	flux_mpk_uaccess_enter();
	result = syscall_table[number](a1, a2, a3, a4, a5, a6);
	instrumentation_end();

	if (unlikely(result < 0) && error_needs_frame(result))
		return (struct flux_call_result){ result, FLUX_CALL_EXIT };
	/* Assembly publishes RETURN before its final exit-work flag check. */
	flux_mpk_uaccess_exit();
	arch_exit_to_user_mode();
	return (struct flux_call_result){ result, FLUX_CALL_RETURN };
}

/* Callee state is materialized by assembly after the C ABI has restored it. */
void __noreturn flux_riscv_syscall_cfull(struct pt_regs *regs,
				      unsigned long action, long result)
{
	struct tls_pcpu *pcpu = flux_current_pcpu();

	/* RETURN may have selected this path; publish kernel state before UIE. */
	pcpu->in_kernel = true;
	((struct flux_riscv_gate *)pcpu->entry_stack)->phase = FLUX_GATE_KERNEL;
	prepare_c_packet(regs);
	if (action == FLUX_CALL_ENTER) {
		syscall_full_entry(regs);
	} else {
		regs->a0 = result;
		local_irq_enable();
		syscall_exit_to_user_mode(regs);
		flux_mpk_uaccess_exit();
	}
	flux_return_user(regs);
}

void flux_riscv_syscall_native(struct pt_regs *regs)
{
	syscall_full_entry(regs);
}

void flux_riscv_finish_syscall(struct pt_regs *regs, long result)
{
	this_cpu_write(tls_pcpu.in_kernel, true);
	flux_riscv_gate()->phase = FLUX_GATE_KERNEL;
	prepare_c_packet(regs);
	regs->a0 = result;
	flux_mpk_uaccess_enter();
	local_irq_enable();
	syscall_exit_to_user_mode(regs);
	flux_mpk_uaccess_exit();
}

/*
 * Trusted runtime callbacks use the same syscall table on their own stack.
 * Preserve an outer user frame: callbacks may nest inside a Flux syscall.
 */
void flux_riscv_syscall_env(struct pt_regs *regs)
{
	struct pt_regs *old = current->thread.regs;
	unsigned int depth = flux_mpk_uaccess_suspend();
	long nr;

	normalize_env_call(regs);
	regs->orig_a0 = regs->a0;
	regs->a0 = -ENOSYS;
	regs->umode = 0;
	current->thread.regs = regs;
	enter_from_user_mode(regs);
	nr = syscall_enter_from_user_mode_work(regs, regs->a7);
	this_cpu_inc(tls_pcpu.env_syscall_depth);
	regs->a0 = dispatch(regs, nr);
	this_cpu_dec(tls_pcpu.env_syscall_depth);
	current->thread.regs = old;
	flux_mpk_uaccess_resume(depth);
	/* Env returns to trusted runtime C; user work waits for a user return. */
	exit_to_user_mode();
	enter_from_user_mode(regs);
}

SYSCALL_DEFINE3(riscv_flush_icache, unsigned long, start, unsigned long, end,
		unsigned long, flags)
{
	if (start > end || flags & ~1UL)
		return -EINVAL;
	/* The host owns instruction-cache synchronization for projected pages. */
	return flux_host_flush_icache(start, end, flags);
}
