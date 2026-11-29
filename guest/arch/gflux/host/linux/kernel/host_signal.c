#define pr_fmt(fmt) "signal: " fmt

#include <gflux/linux/signal.h>
#include <linux/smp.h>
#include <linux/entry-common.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/mm.h>
#include <linux/mm_types.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/signal.h>
#include <linux/percpu.h>
#include <linux/cpumask.h>
#include <linux/irqflags.h>
#include <linux/pid.h>
#include <linux/kernel.h>
#include <linux/kstrtox.h>
#include <linux/uaccess.h>
#include <asm/extable.h>
#include <asm/fault.h>
#include "../mm.h"
#include <asm/host_ops.h>
#include <asm/mmu.h>
#include <asm/processor.h>
#include <asm/ptrace.h>
#include <asm/signal.h>
#include <asm/syscalls.h>
#include <asm/current.h>
#include <asm/syscall.h>
#include <asm/irq.h>
#include <uapi/asm-generic/ucontext.h>
#include <gflux/linux/guest_image.h>
#include <gflux/linux/control.h>


DEFINE_PER_CPU(struct gflux_sig_list, gflux_sig_lists);
static bool gflux_sig_initialized = false;
static struct pid *gflux_init_pid;
static struct pid *gflux_sig_get_init_pid(void);

static bool gflux_sig_prepare_vector(void *ucontext, unsigned int vector)
{
	return gflux_prepare_user_irq(ucontext, vector, false);
}

static bool gflux_host_signal_enter(void)
{
	unsigned int depth = this_cpu_read(tls_pcpu.host_signal_depth);

	if (unlikely(depth == (unsigned int)-1))
		return false;
	this_cpu_write(tls_pcpu.host_signal_depth, depth + 1);
	return true;
}

static void gflux_host_signal_exit(void)
{
	unsigned int depth = this_cpu_read(tls_pcpu.host_signal_depth);

	if (WARN_ON_ONCE(!depth))
		return;
	this_cpu_write(tls_pcpu.host_signal_depth, depth - 1);
}

static __init int gflux_sig_init(void)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		struct gflux_sig_list *list = &per_cpu(gflux_sig_lists, cpu);

		init_llist_head(&list->pending);
	}

	gflux_sig_initialized = true;

	pr_info("signal lists initialized\n");

	return 0;
}
late_initcall(gflux_sig_init);

/*
 * Host signal entry always touches only the atomic pending head. A real or
 * nested IRQ entry may nest the consumer, so
 * return a detached batch whose cursor stays private to that entry's C stack.
 * Reversing the producer LIFO preserves arrival order within each batch.
 */
struct llist_node *gflux_sig_take_batch(int cpu)
{
	struct gflux_sig_list *list;
	struct llist_node *batch;

	if (cpu < 0 || cpu >= nr_cpu_ids)
		return NULL;

	list = &per_cpu(gflux_sig_lists, cpu);
	batch = llist_del_all(&list->pending);
	return batch ? llist_reverse_order(batch) : NULL;
}

static bool gflux_sig_is_sync_fault(int sig, const siginfo_t *si)
{
	if (!si || si->si_signo != sig || si->si_code <= 0)
		return false;

	switch (sig) {
	case SIGSEGV:
	case SIGBUS:
	case SIGILL:
	case SIGFPE:
	case SIGTRAP:
		return true;
	default:
		return false;
	}
}

static bool gflux_sig_try_fixup_fault(int sig, const siginfo_t *si,
					  void *ucontext)
{
	struct ucontext *uc = ucontext;
	struct sigcontext *sc;
	struct pt_regs regs = { 0 };
	unsigned long fault_addr;

	if (!gflux_sig_is_sync_fault(sig, si) || !uc)
		return false;

	sc = &uc->uc_mcontext;
	fault_addr = sc->cr2 ?: (unsigned long)si->si_addr;

	/*
	 * Host faults raised by gflux uaccess helpers have to be fixed up
	 * against the exact register image at the faulting instruction. In
	 * particular, rep movsb/stosb uses cx/di/si as live in/out operands and
	 * returns the remaining byte count after the exception-table fixup.
	 */
	regs.r15 = sc->r15;
	regs.r14 = sc->r14;
	regs.r13 = sc->r13;
	regs.r12 = sc->r12;
	regs.bp = sc->bp;
	regs.bx = sc->bx;
	regs.r11 = sc->r11;
	regs.r10 = sc->r10;
	regs.r9 = sc->r9;
	regs.r8 = sc->r8;
	regs.cx = sc->cx;
	regs.dx = sc->dx;
	regs.si = sc->si;
	regs.di = sc->di;
	regs.ax = sc->ax;
	regs.ip = sc->ip;
	regs.flags = sc->flags;
	regs.sp = sc->sp;

	if (!fixup_exception(&regs, sc->trapno, sc->err, fault_addr))
		return false;

	sc->r15 = regs.r15;
	sc->r14 = regs.r14;
	sc->r13 = regs.r13;
	sc->r12 = regs.r12;
	sc->bp = regs.bp;
	sc->bx = regs.bx;
	sc->r11 = regs.r11;
	sc->r10 = regs.r10;
	sc->r9 = regs.r9;
	sc->r8 = regs.r8;
	sc->cx = regs.cx;
	sc->dx = regs.dx;
	sc->si = regs.si;
	sc->di = regs.di;
	sc->ax = regs.ax;
	sc->ip = regs.ip;
	sc->flags = regs.flags;
	sc->sp = regs.sp;
	return true;
}

static bool gflux_sig_parse_control_signal(int sig, const siginfo_t *si,
					  struct gflux_sig_entry *entry)
{
	unsigned int packed;
	unsigned int op;
	unsigned int signo;

	if (!si || sig != GFLUX_SIGNAL_CTRL_DOORBELL || si->si_code != SI_QUEUE)
		return false;

	packed = (unsigned int)si->si_value.sival_int;
	op = gflux_signal_ctrl_op(packed);
	signo = gflux_signal_ctrl_signo(packed);

	if (op == GFLUX_SIGNAL_CTRL_NONE)
		return false;

	entry->ctrl_op = (int)op;
	entry->ctrl_arg = gflux_signal_ctrl_arg(packed);

	switch (op) {
	case GFLUX_SIGNAL_CTRL_KILL:
		if (!valid_signal((int)signo))
			return false;
		entry->sig_nr = (int)signo;
		entry->sig_code = SI_QUEUE;
		entry->sig_addr = 0;
		entry->sig_info_errno = 0;
		entry->sig_info_pid = 0;
		entry->sig_info_uid = 0;
		entry->sig_has_info = true;
		entry->sig_pid = gflux_sig_get_init_pid();
		return true;
#ifdef CONFIG_GFLUX_RUNC
	case GFLUX_SIGNAL_CTRL_EXEC:
	case GFLUX_SIGNAL_CTRL_RESOURCE:
		entry->sig_nr = 0;
		entry->sig_code = SI_QUEUE;
		entry->sig_addr = 0;
		entry->sig_has_info = false;
		entry->sig_pid = NULL;
		return true;
#endif
	default:
		return false;
	}
}

static struct pid *gflux_sig_get_init_pid(void)
{
	struct pid *pid;

	pid = gflux_init_pid;
	if (pid)
		get_pid(pid);

	return pid;
}

static struct pid *gflux_sig_get_current_task_pid(int gflux_cpu)
{
	struct task_struct *target;

	target = per_cpu(tls_pcpu.current_task, gflux_cpu);
	if (!target)
		return NULL;

	return get_task_pid(target, PIDTYPE_PID);
}

void gflux_signal_register_init_task(struct task_struct *task)
{
	struct pid *old;
	struct pid *new;

	if (!task)
		return;

	new = get_task_pid(task, PIDTYPE_PID);
	if (!new)
		return;

	old = gflux_init_pid;
	gflux_init_pid = new;

	if (old)
		put_pid(old);

	pr_info("registered init task pid %d\n", task_pid_nr(task));
}

void gflux_signal_unregister_init_task(struct task_struct *task)
{
	struct pid *old = NULL;
	struct pid *task_pid = NULL;

	if (task)
		task_pid = get_task_pid(task, PIDTYPE_PID);

	if (gflux_init_pid &&
	    (!task_pid || gflux_init_pid == task_pid)) {
		old = gflux_init_pid;
		gflux_init_pid = NULL;
	}

	if (task_pid)
		put_pid(task_pid);
	if (old)
		put_pid(old);
}

/*
 * Linux owns application VMAs and page tables. Host SIGSEGV/SIGBUS faults
 * enter handle_mm_fault(), and the resulting pages are projected into the
 * active host mm. CONFIG_MMU selects this architecture mechanism.
 */

/*
 * Try to resolve a application page fault (SIGSEGV/SIGBUS) via handle_mm_fault.
 * Returns true if the fault was resolved and the instruction should be retried.
 */
/*
 * A valid read-only user stack can reject the implicit IRQ entry frame
 * stores. Drain a captured pending vector on the protected task stack, then
 * retry the interrupted instruction. Never report the runtime's store as an
 * application SIGSEGV. A real instruction fault remains observable on retry.
 */

static unsigned int gflux_x86_fault_flags(unsigned long error)
{
	unsigned int flags = FAULT_FLAG_DEFAULT;

	if (error & 0x2)
		flags |= FAULT_FLAG_WRITE;
	if (error & 0x10)
		flags |= FAULT_FLAG_INSTRUCTION;
	return flags;
}

void gflux_arch_defer_fault_signal(void)
{
	gflux_defer_signal_delivery(raw_smp_processor_id());
}

static bool gflux_try_handle_user_fault(int *sigp, siginfo_t *si, void *ucontext,
				       bool interrupted_in_atomic, bool deferred)
{
	struct ucontext *uc = ucontext;
	struct gflux_fault_context context;
	struct sigcontext *sc;
	int sig = *sigp;

	if ((sig != SIGSEGV && sig != SIGBUS) || !uc || !si)
		return false;
	/*
	 * Only host page faults belong to the SKAS MM fault bridge.  Other x86
	 * exceptions, such as the #GP raised when PR_SET_TSC disables RDTSC,
	 * also arrive as SIGSEGV but carry SI_KERNEL (or another non-page-fault
	 * code).  Treating their stale CR2 value as a page fault can consume the
	 * signal and retry the instruction after the kernel-side handler has
	 * temporarily re-enabled TSC.  SEGV_PKUERR is a page fault too: an SKAS
	 * alias can retain stale permission state while its gflux PTE already
	 * permits the access, and that narrow case is repaired below.
	 */
	if (sig == SIGSEGV && si->si_code != SEGV_MAPERR &&
	    si->si_code != SEGV_ACCERR && si->si_code != SEGV_PKUERR)
		return false;

	if (!current->mm)
		return false;
	sc = &uc->uc_mcontext;
	context.address = sc->cr2 ?: (unsigned long)si->si_addr;
	context.flags = gflux_x86_fault_flags(sc->err);
	context.in_kernel = this_cpu_read(tls_pcpu.in_kernel);
	context.deferred = deferred;
	context.interrupted_in_atomic = interrupted_in_atomic;
	context.on_user_return = gflux_syscall_on_user_return_path(sc->ip);
	if (deferred || !context.in_kernel)
		context.flags |= FAULT_FLAG_USER;
	return gflux_resolve_user_fault(sigp, si, &context);
}

/*
 * Entry still has IRQ mask clear. Move this fault out of the task's pending slot
 * before an IRQ handler or UIRET can admit a nested entry. Each continuation
 * owns its snapshot, so a nested interrupt cannot consume the outer fault
 * using the nested interrupt's unrelated register frame.
 */
void gflux_take_deferred_fault(struct gflux_deferred_fault *fault)
{
	struct thread_struct *thread = &current->thread;

	fault->address = thread->fault_address;
	fault->error = thread->fault_error;
	fault->code = thread->fault_code;
	fault->signal = thread->fault_signal;
	thread->fault_signal = 0;
}


/*
 * Consume a user fault only after UIRET has ended the host-signal interval.
 * RETRY_NOWAIT is not a no-sleep contract for every Linux vm_ops->fault
 * implementation (notably shmem). Let Linux wait normally with a live receiver.
 */
void gflux_complete_user_fault(struct pt_regs *regs,
			      const struct gflux_deferred_fault *fault)
{
	struct ucontext uc = { };
	siginfo_t si = { };
	int sig = fault->signal;

	if (!sig)
		return;
	si.si_signo = sig;
	si.si_code = fault->code;
	si.si_addr = (void *)fault->address;
	uc.uc_mcontext.cr2 = fault->address;
	uc.uc_mcontext.err = fault->error;
	uc.uc_mcontext.ip = regs->ip;
	uc.uc_mcontext.sp = regs->sp;
	uc.uc_mcontext.trapno = 14;

	if (!gflux_try_handle_user_fault(&sig, &si, &uc, false, true))
		force_sig_fault(sig, si.si_code, si.si_addr);
}

/*
 * Kernel uaccess needs the interrupted instruction's exception-table fixup,
 * while a fault in the final user-return stack preparation needs user exit.
 * Both run after rt_sigreturn/UIRET, with no host frame holding the receiver.
 */
void gflux_complete_kernel_fault(struct pt_regs *regs,
				const struct gflux_deferred_fault *fault)
{
	struct ucontext uc = { };
	siginfo_t si = { };
	unsigned long addr = fault->address;
	unsigned long error = fault->error;
	int sig = fault->signal;

	if (!sig)
		return;
	si.si_signo = sig;
	si.si_code = fault->code;
	si.si_addr = (void *)addr;
	uc.uc_mcontext.cr2 = addr;
	uc.uc_mcontext.err = error;
	uc.uc_mcontext.ip = regs->ip;
	uc.uc_mcontext.sp = regs->sp;
	uc.uc_mcontext.trapno = 14;

	/* Keep kernel fault permissions and exception semantics. */
	if (gflux_try_handle_user_fault(&sig, &si, &uc, false, false))
		return;
	if (fixup_exception(regs, 14, error, addr))
		return;
	if (gflux_syscall_on_user_return_path(regs->ip)) {
		struct pt_regs *user_regs = task_sys_regs(current);

		current->thread.regs = user_regs;
		force_sig_fault(sig, si.si_code, si.si_addr);
		irqentry_exit_to_user_mode(user_regs);
		syscall_ret_to_user(user_regs);
	}
	pr_err("unhandled deferred kernel fault at %lx, address %lx\n",
	       (unsigned long)regs->ip, addr);
	BUG();
}

/*
 * Unlike ordinary application faults, kernel uaccess and the final return
 * stack preparation can block in the MM core. Do not let them schedule while
 * the host signal frame quarantines this CPU's receiver.
 */
static bool gflux_defer_kernel_fault(int sig, siginfo_t *si, void *ucontext)
{
	struct ucontext *uc = ucontext;
	struct sigcontext *sc;
	unsigned long addr;

	if (!uc || !si || !current->mm ||
	    !this_cpu_read(tls_pcpu.in_kernel) ||
	    this_cpu_read(tls_pcpu.host_signal_depth) != 1 ||
	    current->thread.fault_signal ||
	    (sig != SIGSEGV && sig != SIGBUS))
		return false;
	if (sig == SIGSEGV && si->si_code != SEGV_MAPERR &&
	    si->si_code != SEGV_ACCERR && si->si_code != SEGV_PKUERR)
		return false;

	sc = &uc->uc_mcontext;
	if (sc->sp < (unsigned long)task_stack_page(current) + PAGE_SIZE ||
	    sc->sp >= task_stack_top(current))
		return false;
	addr = sc->cr2 ?: (unsigned long)si->si_addr;
	if (!gflux_user_alias_addr_valid(addr))
		return false;
	if (gflux_repair_present_user_alias_atomic(current->mm, addr,
					  gflux_x86_fault_flags(sc->err)))
		return true;
	if (!gflux_prepare_user_irq(ucontext, GFLUX_IRQ_VECTOR_SIGNAL, true))
		return false;

	current->thread.fault_address = addr;
	current->thread.fault_error = sc->err;
	current->thread.fault_code = si->si_code;
	current->thread.fault_signal = sig;
	return true;
}

/*
 * Reuse the signal IRQ entry. The host frame is consumed by rt_sigreturn
 * before any sleepable page-fault work begins.
 * Present-PTE projection repair keeps its existing atomic fast path.
 */
static bool gflux_defer_user_fault(int sig, siginfo_t *si, void *ucontext)
{
	struct ucontext *uc = ucontext;
	struct sigcontext *sc;
	unsigned long addr;
	bool prepared;

	if (!uc || !si || !current->mm ||
	    this_cpu_read(tls_pcpu.in_kernel) ||
	    this_cpu_read(tls_pcpu.host_signal_depth) != 1 ||
	    current->thread.fault_signal ||
	    (sig != SIGSEGV && sig != SIGBUS))
		return false;
	if (sig == SIGSEGV && si->si_code != SEGV_MAPERR &&
	    si->si_code != SEGV_ACCERR && si->si_code != SEGV_PKUERR)
		return false;
	sc = &uc->uc_mcontext;
	addr = sc->cr2 ?: (unsigned long)si->si_addr;
	if (!gflux_user_alias_addr_valid(addr) ||
	    gflux_syscall_on_user_return_path(sc->ip))
		return false;

	/* An active POSIX frame can repair the trusted alias only. Stage the
	 * task continuation so its application root receives the same leaf.
	 */
	prepared = sc->trapno == 14 &&
		   gflux_prepare_user_irq(uc, GFLUX_IRQ_VECTOR_SIGNAL, true);
	if (!prepared)
		return false;
	current->thread.fault_address = addr;
	current->thread.fault_error = sc->err;
	current->thread.fault_code = si->si_code;
	current->thread.fault_signal = sig;
	return true;
}

static bool gflux_try_handle_kernel_vmalloc_fault(int sig, const siginfo_t *si,
						 void *ucontext)
{
	struct ucontext *uc = ucontext;
	struct sigcontext *sc;
	unsigned long addr;
	bool was_in_kernel;
	int ret;

	if ((sig != SIGSEGV && sig != SIGBUS) || !si || !uc)
		return false;
	/*
	 * vmalloc alias repair only handles host page faults.  Other x86
	 * exceptions can also arrive as SIGSEGV with SI_KERNEL and carry a stale
	 * CR2 value.  In particular, the #GP raised for a disabled RDTSC may leave
	 * CR2 inside VMALLOC_START..VMALLOC_END; consuming it here would silently
	 * retry RDTSC after the signal entry path has re-enabled host TSC access.
	 */
	if (sig == SIGSEGV && si->si_code != SEGV_MAPERR &&
	    si->si_code != SEGV_ACCERR)
		return false;
	sc = &uc->uc_mcontext;
	addr = sc->cr2 ?: (unsigned long)si->si_addr;
	if (addr < VMALLOC_START || addr >= VMALLOC_END)
		return false;

	was_in_kernel = this_cpu_read(tls_pcpu.in_kernel);
	migrate_disable();
	this_cpu_write(tls_pcpu.in_kernel, true);
	ret = gflux_ensure_kernel_vmalloc_alias(addr, sc->err & 0x2);
	this_cpu_write(tls_pcpu.in_kernel, was_in_kernel);
	migrate_enable();

	/*
	 * A signal frame cannot wait behind the global alias transaction. If its
	 * NOWAIT request loses that race, return through libc rt_sigreturn so the
	 * original instruction retries. Only a permanent mismatch is unhandled.
	 * The queued signal is drained at the next IRQ boundary.
	 */
	return !ret || ret == -EAGAIN;
}

static void gflux_host_signal_unpin_no_resched(void)
{
	/*
	 * The Linux signal frame is still live until libc invokes rt_sigreturn.
	 * The outermost migrate_enable() ends with preempt_enable(), which may
	 * otherwise schedule here and move the suspended gflux task away from
	 * the host thread that owns the signal frame and kmod record.
	 *
	 * Hold one outer preemption reference while ending the migration pin,
	 * then drop it without scheduling.  IRQ mask remains clear across the
	 * immediately following libc restorer, so no other gflux entry can
	 * intervene before the host kernel consumes the frame.
	 */
	preempt_disable();
	migrate_enable();
	preempt_enable_no_resched();
}

int gflux_signal_handler(int sig, void *info, void *ucontext, int gflux_cpu)
{
	bool staged_entry;
	bool interrupted_in_atomic;
	bool restore_tsc;
	int handled = 0;
	struct gflux_sig_list *list;
	struct gflux_sig_entry *entry;
	struct task_struct *target;
	siginfo_t *si = info;

	/* Keep the per-CPU ownership below paired across sleepable fault work. */
	/*
	 * Snapshot the interrupted state before this handler adds its own migration
	 * pin.  A nested host signal sees the outer pin and therefore remains
	 * guarded from sleeping MM work.
	 */
	interrupted_in_atomic = in_atomic() || pagefault_disabled();
	migrate_disable();
	if (unlikely(!gflux_host_signal_enter())) {
		gflux_host_signal_unpin_no_resched();
		return 0;
	}
	restore_tsc = gflux_tsc_enter_kernel_mode();

	if ((sig == GFLUX_SIGNAL_EVENT_TIMER || sig == GFLUX_SIGNAL_EVENT_THREAD_IRQ) &&
	    ucontext && gflux_cpu == raw_smp_processor_id() &&
	    gflux_try_kernel_irq(&((struct ucontext *)ucontext)->uc_mcontext,
				      sig == GFLUX_SIGNAL_EVENT_TIMER ?
				      GFLUX_IRQ_VECTOR_TIMER : GFLUX_THREAD_IRQ_DRAIN)) {
		handled = 1;
		goto out_restore_tsc;
	}
	if (sig == GFLUX_SIGNAL_EVENT_THREAD_IRQ) {
		/* Leave the endpoint untouched until the IRQ frame is installed. */
		if (gflux_cpu != raw_smp_processor_id() ||
		    !gflux_sig_prepare_vector(ucontext, GFLUX_THREAD_IRQ_DRAIN))
			handled = -EFAULT;
		else
			handled = 1;
		goto out_restore_tsc;
	}
	if (sig == GFLUX_SIGNAL_EVENT_TIMER) {
		/* An unavailable frame leaves the POSIX timer armed for retry. */
		if (gflux_cpu == raw_smp_processor_id())
			handled = gflux_sig_prepare_vector(ucontext,
							  GFLUX_IRQ_VECTOR_TIMER);
		goto out_restore_tsc;
	}
	if (!valid_signal(sig))
		goto out_restore_tsc;



	if (gflux_try_handle_kernel_vmalloc_fault(sig, si, ucontext))
		goto out_restore_tsc;

	/*
	 * Try skas user-fault handling first: a fault on a valid user VMA
	 * (from application code or gflux-kernel uaccess into skas memory) is
	 * resolved by handle_mm_fault. Only if that fails do we fall back to
	 * the uaccess exception fixup (for genuinely bad user pointers).
	 */
	if (!interrupted_in_atomic && gflux_defer_kernel_fault(sig, si, ucontext))
		goto out_restore_tsc;

	if (!interrupted_in_atomic && gflux_defer_user_fault(sig, si, ucontext))
		goto out_restore_tsc;

	if (gflux_try_handle_user_fault(&sig, si, ucontext,
				       interrupted_in_atomic, false))
		goto out_restore_tsc;

	if (gflux_sig_try_fixup_fault(sig, si, ucontext))
		goto out_restore_tsc;

	if (!gflux_sig_initialized)
		goto out_restore_tsc;

	if (gflux_cpu < 0 || gflux_cpu >= nr_cpu_ids) {
		pr_warn_ratelimited(
			"recovered signal %d for unknown gflux CPU %d\n",
			sig, gflux_cpu);
		goto out_restore_tsc;
	}
	entry = kmalloc(sizeof(*entry), GFP_ATOMIC);
	if (!entry)
		goto out_restore_tsc;

	entry->sig_nr = sig;
	entry->ctrl_op = GFLUX_SIGNAL_CTRL_NONE;
	entry->ctrl_arg = 0;
	entry->sig_code = 0;
	entry->sig_addr = 0;
	entry->sig_has_info = false;
	entry->sig_info_errno = 0;
	entry->sig_info_pid = 0;
	entry->sig_info_uid = 0;
	entry->sig_pid = NULL;

	if (gflux_sig_parse_control_signal(sig, si, entry))
		goto out_queue;

	if (si && si->si_signo == sig) {
		entry->sig_code = si->si_code;
		entry->sig_info_errno = si->si_errno;
		entry->sig_info_pid = si->si_pid;
		entry->sig_info_uid = si->si_uid;
		entry->sig_has_info = true;
		switch (sig) {
		case SIGSEGV:
		case SIGBUS:
		case SIGILL:
		case SIGFPE:
		case SIGTRAP:
			entry->sig_addr = (unsigned long)si->si_addr;
			break;
		default:
			break;
		}
	}

	/*
	 * Control signals parsed above are container/runtime requests and pick
	 * their own target, normally init.  Ordinary host-delivered signals are
	 * different: in multiproc mode they may be the host representation of a
	 * gflux task signal, so deliver them to the gflux task that was running
	 * on the interrupted gflux CPU instead of collapsing them onto init.
	 */
	entry->sig_pid = gflux_sig_get_current_task_pid(gflux_cpu);

	target = per_cpu(tls_pcpu.current_task, gflux_cpu);
	if (target && !entry->sig_pid)
		entry->sig_pid = get_task_pid(target, PIDTYPE_PID);

out_queue:
	staged_entry = gflux_sig_prepare_vector(ucontext, GFLUX_IRQ_VECTOR_SIGNAL);

	list = &per_cpu(gflux_sig_lists, gflux_cpu);
	llist_add(&entry->sig_node, &list->pending);

	/*
	 * A staged frame resumes at the IRQ entry after the libc restorer
	 * consumes the Linux signal frame. If the interrupted stack cannot
	 * accept that frame, post the notification and let the next IRQ
	 * boundary drain the queued work.
	 */
	if (!staged_entry)
		gflux_defer_signal_delivery(gflux_cpu);

out_restore_tsc:
	gflux_tsc_restore_user_mode(restore_tsc);
	gflux_host_signal_exit();
	gflux_host_signal_unpin_no_resched();
	return handled;
}
