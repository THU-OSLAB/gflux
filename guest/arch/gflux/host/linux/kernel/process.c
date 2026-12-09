#include <asm/host_call.h>
#define pr_fmt(fmt) "process: " fmt

#include <asm/switcher.h>
#include <linux/entry-common.h>
#include <linux/irqflags.h>
#include <linux/sched.h>
#include <linux/ptrace.h>
#include <linux/module.h>
#include <linux/mm_types.h>
#include <linux/pagemap.h>
#include <linux/gfp.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/prctl.h>
#include <linux/sched/task.h>
#include <linux/sched/task_stack.h>
#include <linux/uaccess.h>
#include <linux/binfmts.h>
#include <linux/elf.h>
#include <gflux/linux/guest_image.h>
#include <asm/host_ops.h>
#include <asm/hostfs.h>
#include <asm/vdso.h>
#include <asm/syscalls.h>
#include <asm/host_dev.h>
#include <asm/current.h>
#include <asm/mmu_context.h>
#include <asm/smp.h>
#include <asm/ptrace.h>
#include <asm/switch_to.h>
#include <asm/fpu.h>
#include <asm/irq.h>
#include <asm/cpuid.h>
#include <asm/processor.h>
#include <linux/elfcore.h>
#include <asm/syscall.h>
#include <uapi/asm/prctl.h>
#include <uapi/asm/unistd_64.h>

DEFINE_PER_CPU_ALIGNED(struct tls_pcpu, tls_pcpu) = {
	.current_task = &init_task,
	.stack_top = (unsigned long)init_stack + THREAD_SIZE,
	.irq_stack_top = (unsigned long)init_stack + (THREAD_SIZE / 2),
	.preempt_count = INIT_PREEMPT_COUNT,
	.host_tid = -1,
	.in_kernel = true,
	/* The boot CPU's page; secondary CPUs attach their own when they start. */
	.thread_state = &gflux_thread_pages[0].state,
};
EXPORT_PER_CPU_SYMBOL(tls_pcpu);

/* PR_SET_TSC applies to the Linux thread; gflux task state is tracked separately. */
DEFINE_PER_CPU(bool, gflux_host_tsc_disabled);

static long gflux_host_set_tsc_mode(unsigned int val)
{
	long ret = host_prctl(PR_SET_TSC, val);

	if (!ret)
		this_cpu_write(gflux_host_tsc_disabled,
			       val == PR_TSC_SIGSEGV);
	return ret;
}

bool gflux_tsc_enter_kernel_mode(void)
{
	bool restore = this_cpu_read(gflux_host_tsc_disabled);

	if (restore)
		gflux_host_set_tsc_mode(PR_TSC_ENABLE);
	return restore;
}

void gflux_tsc_restore_user_mode(bool restore)
{
	if (restore)
		gflux_host_set_tsc_mode(PR_TSC_SIGSEGV);
}

void disable_TSC(void)
{
	set_thread_flag(TIF_NOTSC);
}

void enable_TSC(void)
{
	clear_thread_flag(TIF_NOTSC);
	gflux_host_set_tsc_mode(PR_TSC_ENABLE);
}

int get_tsc_mode(unsigned long adr)
{
	unsigned int val;

	if (test_thread_flag(TIF_NOTSC))
		val = PR_TSC_SIGSEGV;
	else
		val = PR_TSC_ENABLE;

	return put_user(val, (unsigned int __user *)adr);
}

int set_tsc_mode(unsigned int val)
{
	if (val == PR_TSC_SIGSEGV) {
		disable_TSC();
	} else if (val == PR_TSC_ENABLE) {
		enable_TSC();
	} else {
		return -EINVAL;
	}

	return 0;
}

static int copy_fpstate(struct task_struct *p)
{
	struct xregs_state *child_xstate = task_xstate(p);
	struct xregs_state *current_xstate = task_xstate(current);

	/* Eager entry saves must survive fork's host calls and scheduling. */
	if (!test_thread_flag(TIF_NEED_FPU_LOAD)) {
		save_xstate_full(current_xstate);
		set_thread_flag(TIF_NEED_FPU_LOAD);
	}
	memcpy(child_xstate, current_xstate, gflux_xstate_copy_size);
	set_tsk_thread_flag(p, TIF_NEED_FPU_LOAD);
	return 0;
}

int arch_dup_task_struct(struct task_struct *dst, struct task_struct *src)
{
	memcpy(dst, src, arch_task_struct_size);
	return 0;
}

int init_new_context(struct task_struct *tsk, struct mm_struct *mm)
{
	long id;

	mm->task_size = TASK_SIZE;
	mm->context.aspace_id = 0;
	atomic64_set(&mm->context.pte_epoch, 0);
	/* Kernel bootstrap mms do not execute applications. The app exec below
	 * and forks from a published application mm allocate real roots.
	 */
	if (!test_tsk_thread_flag(tsk, TIF_USER) ||
	    (tsk != current && !current->mm->context.aspace_id))
		return 0;
	id = gflux_host_dev_call_mm(GFLUX_DEV_IO_ASPACE_CREATE, 0);
	if (id < 0)
		return id;
	mm->context.aspace_id = id;
	return 0;
}

void destroy_context(struct mm_struct *mm)
{
	if (mm->context.aspace_id)
		BUG_ON(gflux_host_dev_call_mm(GFLUX_DEV_IO_ASPACE_DESTROY,
					     mm->context.aspace_id));
}

int copy_thread(struct task_struct *p, const struct kernel_clone_args *args)
{
	unsigned long clone_flags = args->flags;
	unsigned long sp = args->stack;
	unsigned long tls = args->tls;
	struct pt_regs *regs;
	struct fork_frame *fork_frame;
	struct inactive_task_frame *frame;



	regs = p->thread.regs = task_sys_regs(p);
	fork_frame = container_of(regs, struct fork_frame, regs);
	frame = &fork_frame->frame;
	frame->bp = encode_frame_pointer(regs);
	frame->ret_addr = (unsigned long)ret_from_fork_asm;
	p->thread.sp = (unsigned long)fork_frame;
	p->thread.host_uaccess = false;
	/* A child starts in guest code; a kernel thread has no application TLS. */
	p->thread.host_code = false;
	p->thread.fsbase = 0;
	p->thread.publish.count = 0;
	p->thread.nr_publish_retries = 0;

	copy_fpstate(p);

	if (likely(args->fn)) {
		if (unlikely(args->idle))
			return 0;
		memset(regs, 0, sizeof(struct pt_regs));
		kthread_frame_init(frame, args->fn, args->fn_arg);
		return 0;
	}

	frame->bx = 0;
	/*
	 * Fork-family syscalls always build their complete user frame in the fixed
	 * task-top slot. current->thread.regs may transiently name a lower-half
	 * IRQ frame and must not become the child's persistent return context.
	 */
	memcpy(regs, task_sys_regs(current), sizeof(struct pt_regs));
	regs->ax = 0;
	if (sp)
		regs->sp = sp;

	if (clone_flags & CLONE_SETTLS) {
		if (tls >= TASK_SIZE_MAX)
			return -EPERM;
		p->thread.fsbase = tls;
	} else {
		/* The application may have changed FS itself with WRFSBASE. */
		p->thread.fsbase = gflux_task_fsbase(current);
	}

	return 0;
}

/*
 * Host process code reads its thread-local storage through FS, while guest
 * code runs with the current task's application FS base loaded. Enter host
 * code before calling into the host process and leave it afterwards. A task
 * switched out in host code resumes with the TLS of the host thread that runs
 * it next (see __switch_to()). Returns whether this call entered host code.
 */
bool gflux_host_code_enter(void)
{
	struct thread_struct *thread = &current->thread;

	if (thread->host_code)
		return false;
	thread->fsbase = rdfsbase();
	thread->host_code = true;
	wrfsbase(this_cpu_read(tls_pcpu.host_fsbase));
	return true;
}

void gflux_host_code_leave(bool entered)
{
	struct thread_struct *thread = &current->thread;

	if (!entered)
		return;
	thread->host_code = false;
	wrfsbase(thread->fsbase);
}

/* The application FS base of task, which the register holds while it runs guest code. */
unsigned long gflux_task_fsbase(struct task_struct *task)
{
	if (task == current && !task->thread.host_code)
		return rdfsbase();
	return task->thread.fsbase;
}

void flush_thread(void)
{
	current->thread.fsbase = 0;
	/* The bootstrap exec keeps the host TLS until it leaves host code. */
	if (!current->thread.host_code)
		wrfsbase(0);
	current->thread.gsbase = 0;
	current->thread.publish.count = 0;
	current->thread.nr_publish_retries = 0;
	memcpy(task_xstate(current), &init_task_xstate, PAGE_SIZE);
	set_thread_flag(TIF_NEED_FPU_LOAD);
}

void start_thread(struct pt_regs *regs, unsigned long new_ip,
		  unsigned long new_sp)
{
	set_thread_flag(TIF_USER);
	current->flags &= ~PF_KTHREAD;
	memset(regs, 0, sizeof(*regs));
	regs->ip = new_ip;
	regs->sp = new_sp;
	/* Host page faults require IF; IRQ uses its separate IRQ mask state. */
	regs->flags = X86_EFLAGS_IF | X86_EFLAGS_FIXED;
	regs->umode = 1;
	regs->orig_ax = -1;
}

/* A CPU retains only the current guest application's shadow root. */
static void bind_aspace(struct mm_struct *mm)
{
	u32 id = mm ? mm->context.aspace_id : 0;

	if (id == raw_cpu_read(tls_pcpu.aspace_id))
		return;
	BUG_ON(gflux_host_dev_call_mm(GFLUX_DEV_IO_ASPACE_BIND, id));
	raw_cpu_write(tls_pcpu.aspace_id, id);
}

void activate_mm(struct mm_struct *prev, struct mm_struct *next)
{
	bind_aspace(next);
}

__no_kmsan_checks struct task_struct *__switch_to(struct task_struct *prev_p,
						  struct task_struct *next_p)
{
	WARN_ON(current != prev_p);

	gflux_fpu_save(prev_p);
	/*
	 * FS holds the running task's application FS base; the switcher never
	 * switches it. A task in host code runs on the TLS of the host thread
	 * that serves this CPU, wherever it last ran.
	 */
	if (!prev_p->thread.host_code)
		prev_p->thread.fsbase = rdfsbase();
	wrfsbase(next_p->thread.host_code ? raw_cpu_read(tls_pcpu.host_fsbase) :
					   next_p->thread.fsbase);
	raw_cpu_write(tls_pcpu.current_task, next_p);
	raw_cpu_write(tls_pcpu.stack_top, task_stack_top(next_p));
	raw_cpu_write(tls_pcpu.irq_stack_top, irq_stack_top(next_p));

	bind_aspace(next_p->mm);

	return prev_p;
}

__visible void ret_from_fork(struct task_struct *prev, struct pt_regs *regs,
			     int (*fn)(void *), void *fn_arg)
{
	int ret;

	schedule_tail(prev);

	/* Is this a kernel thread? */
	if (unlikely(fn)) {
		/* kthreads managed by kthreadd will do_exit() inside kthread() */
		ret = fn(fn_arg);

		/*
		 * A kernel thread is allowed to return here after successfully
		 * calling kernel_execve().  Exit to userspace to complete the
		 * execve() syscall.
		 */
		regs->ax = 0;

		if (ret || !regs->umode)
			do_exit(ret);
	}
	syscall_exit_to_user_mode(regs);
	syscall_ret_to_user(regs);
}

SYSCALL_DEFINE2(arch_prctl, int, option, unsigned long, arg2)
{
	int ret = 0;

	switch (option) {
	case ARCH_SET_FS:
		if (arg2 >= TASK_SIZE_MAX)
			return -EPERM;
		current->thread.fsbase = arg2;
		wrfsbase(arg2);
		break;
	case ARCH_GET_FS:
		ret = put_user(rdfsbase(), (unsigned long __user *)arg2);

		break;
	case ARCH_SET_CPUID:
		ret = -ENODEV;
		break;
	case ARCH_GET_CPUID:
		ret = 1;
		break;
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}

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

#ifdef CONFIG_COREDUMP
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
#endif
