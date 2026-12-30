#define pr_fmt(fmt) "signal: " fmt

#include <gflux/signal.h>
#include <linux/smp.h>
#include <linux/entry-common.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/mm.h>
#include <linux/mm_types.h>
#include <linux/fs.h>
#include <linux/bitops.h>
#include <linux/signal.h>
#include <linux/percpu.h>
#include <linux/cpumask.h>
#include <linux/irqflags.h>
#include <linux/pid.h>
#include <linux/kernel.h>
#include <linux/kstrtox.h>
#include <linux/uaccess.h>
#include <linux/poll.h>
#include <uapi/linux/signalfd.h>
#include <asm/event.h>
#include <asm/host_call.h>
#include <asm/extable.h>
#include <asm/host_signal.h>
#include <asm/mmu.h>
#include <asm/processor.h>
#include <asm/ptrace.h>
#include <asm/signal.h>
#include <asm/syscalls.h>
#include <asm/current.h>
#include <asm/syscall.h>
#include <asm/irq.h>
#include <asm/switcher.h>
#include <uapi/asm-generic/ucontext.h>
#include <gflux/guest_image.h>


DEFINE_PER_CPU_ALIGNED(struct gflux_sig_list, gflux_sig_lists);
static bool gflux_sig_initialized = false;
static int control_fd;
static struct pid *control_target;

static_assert(GFLUX_SIGNAL_STACK_SLOTS == 64);

static __init int gflux_sig_init(void)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		struct gflux_sig_list *list = &per_cpu(gflux_sig_lists, cpu);

		init_llist_head(&list->pending);
		atomic64_set(&list->in_use, 0);
	}

	smp_store_release(&gflux_sig_initialized, true);

	pr_info("signal lists initialized\n");

	return 0;
}
late_initcall(gflux_sig_init);

/*
 * Lock-free, async-signal-safe per-CPU slot allocator. The host signal
 * handler may interrupt SLUB, RCU, or handle_signals() on the same CPU,
 * so it must never touch any allocator or lock.
 */
static struct gflux_sig_entry *gflux_sig_alloc(struct gflux_sig_list *list)
{
	s64 mask = atomic64_read(&list->in_use);

	while ((u64)mask != ~0ULL) {
		unsigned int idx = __ffs64(~(u64)mask);
		s64 next = (s64)((u64)mask | BIT_ULL(idx));

		if (atomic64_try_cmpxchg(&list->in_use, &mask, next))
			return &list->slots[idx];
	}
	return NULL;
}

void gflux_sig_free(int cpu, struct gflux_sig_entry *entry)
{
	struct gflux_sig_list *list = &per_cpu(gflux_sig_lists, cpu);
	unsigned int idx = entry - list->slots;

	if (WARN_ON_ONCE(idx >= GFLUX_SIGNAL_STACK_SLOTS))
		return;
	smp_mb__before_atomic();
	atomic64_andnot((s64)BIT_ULL(idx), &list->in_use);
}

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
	 * Host faults on kernel or bootstrap pointers have to be fixed up
	 * against the exact register image at the faulting instruction. In
	 * particular, rep movsb uses cx/di/si as live in/out operands and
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

/* Process-directed requests stay queued until the workload has a PID.
 * A host event wakes HALT or interrupts an application without running a
 * signal handler on a partially restored guest register file.
 */
static void control_ready(void *data)
{
	struct signalfd_siginfo record;
	struct pid *target = data;
	long n;

	for (;;) {
		kernel_siginfo_t info;
		unsigned int signo;

		n = host_read(control_fd, &record, sizeof(record));
		if (n == -EINTR)
			continue;
		if (n != sizeof(record))
			break;
		if (record.ssi_code != SI_QUEUE ||
		    gflux_signal_ctrl_op(record.ssi_int) != GFLUX_SIGNAL_CTRL_KILL)
			continue;
		signo = gflux_signal_ctrl_signo(record.ssi_int);
		if (!signo || !valid_signal(signo))
			continue;
		clear_siginfo(&info);
		info.si_signo = signo;
		info.si_code = SI_QUEUE;
		kill_pid_info(signo, &info, target);
	}
}

void gflux_control_bind(int fd)
{
	control_fd = fd;
	control_target = get_task_pid(current, PIDTYPE_PID);
	if (gflux_host_event_register(fd, POLLIN, control_ready, control_target) < 0)
		panic("cannot bind manager control descriptor");
}

void gflux_control_unbind(void)
{
	if (!control_target)
		return;
	gflux_host_event_unbind(control_fd);
	put_pid(control_target);
}

static void gflux_host_signal_unpin_no_resched(void)
{
	/*
	 * The Linux signal frame is still live until libc invokes rt_sigreturn.
	 * The outermost migrate_enable() ends with preempt_enable(), which may
	 * otherwise schedule here and move the suspended gflux task away from
	 * the host thread that owns the host signal frame.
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

/*
 * The handler runs with fresh FPU registers; the interrupted ones, possibly
 * the application's live state, are in the host signal frame. Move that state
 * into the task, since this handler may switch tasks or build a signal frame.
 */
static void gflux_fpu_take_sigframe(void *ucontext)
{
	struct ucontext *uc = ucontext;
	struct xregs_state *xstate = task_xstate(current);
	struct _fpstate_64 *fp = (void *)uc->uc_mcontext.fpstate;

	if (test_thread_flag(TIF_NEED_FPU_LOAD) || !test_thread_flag(TIF_USER))
		return;
	memcpy(xstate, fp, min_t(u32, fp->sw_reserved.xstate_size, gflux_xstate_copy_size));
	xstate->header.xfeatures &= GFLUX_XSAVE_MASK;
	set_thread_flag(TIF_NEED_FPU_LOAD);
}

int gflux_signal_handler(int sig, void *info, void *ucontext)
{
	int gflux_cpu;
	bool restore_tsc;
	int handled = 0;
	struct gflux_sig_list *list;
	struct gflux_sig_entry *entry;
	struct task_struct *target;
	siginfo_t *si = info;

	migrate_disable();
	gflux_cpu = smp_processor_id();
	gflux_fpu_take_sigframe(ucontext);
	restore_tsc = gflux_tsc_enter_kernel_mode();

	if (!valid_signal(sig))
		goto out_restore_tsc;

	if (gflux_sig_try_fixup_fault(sig, si, ucontext)) {
		handled = 1;
		goto out_restore_tsc;
	}

	/*
	 * An unhandled synchronous fault in guest kernel context cannot be
	 * resumed: returning >= 0 would re-execute the faulting instruction
	 * forever. Return -1 so the host terminates via exit_by_signal().
	 */
	if (gflux_sig_is_sync_fault(sig, si)) {
		handled = -1;
		goto out_restore_tsc;
	}

	if (!smp_load_acquire(&gflux_sig_initialized))
		goto out_restore_tsc;

	list = &per_cpu(gflux_sig_lists, gflux_cpu);
	entry = gflux_sig_alloc(list);
	if (!entry)
		goto out_restore_tsc;

	entry->sig_nr = sig;
	entry->sig_code = 0;
	entry->sig_addr = 0;
	entry->sig_has_info = false;
	entry->sig_info_errno = 0;
	entry->sig_info_pid = 0;
	entry->sig_info_uid = 0;
	entry->sig_target_pid = 0;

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

	target = READ_ONCE(per_cpu(tls_pcpu.current_task, gflux_cpu));
	if (target)
		entry->sig_target_pid = READ_ONCE(target->pid);

	llist_add(&entry->sig_node, &list->pending);
	gflux_defer_signal_delivery(gflux_cpu);
	handled = 1;

out_restore_tsc:
	gflux_tsc_restore_user_mode(restore_tsc);
	gflux_host_signal_unpin_no_resched();
	return handled;
}
