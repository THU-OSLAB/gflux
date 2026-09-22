// SPDX-License-Identifier: GPL-2.0+
#define pr_fmt(fmt) "uintr: " fmt

#include <linux/types.h>
#include <linux/mm.h>
#include <linux/irq.h>
#include <linux/irqchip.h>
#include <linux/hardirq.h>
#include <linux/interrupt.h>
#include <linux/tick.h>
#include <linux/entry-common.h>
#include <linux/sched/signal.h>
#include <linux/signal.h>
#include <linux/pid.h>
#include <asm/irq.h>
#include <asm/irq_regs.h>
#include <asm/irqflags.h>
#include <asm/processor.h>
#include <asm/x86/fpu.h>
#include <asm/x86/syscall.h>
#include <asm/xol.h>
#include <asm/signal.h>
#include <uapi/asm/gflux_ops.h>
#include <uapi/asm/gflux_oci.h>
#include <uapi/asm/mpk.h>
#include <asm/x86/uintr.h>
#include <asm/notify.h>
#include <asm/context.h>
#include <asm/local_return.h>
#include <asm/platform.h>
#include <uapi/asm/gflux_boot.h>

extern int uintr_timer_irq;

void __noreturn gflux_notify_return(struct pt_regs *regs
#ifdef CONFIG_GFLUX_MPK
				 , unsigned int pkru
#endif
)
{
#ifndef CONFIG_GFLUX_MPK
	unsigned int pkru = GFLUX_MPK_KERNEL_PKRU;
#endif
	gflux_return_regs(regs, rdfsbase(), pkru, true);
}

#define UINTR_IS(name, v) ((v) == (GFLUX_UINTR_VECTOR_##name))

struct gflux_uipi_pcpu gflux_uipi[NR_CPUS] __read_mostly;

extern char __gflux_syscall_fast_end[];
extern char __gflux_syscall_rewrite_fast_end[];
extern void gflux_syscall_rewrite_fast(void);

static __always_inline bool gflux_uintr_on_user_return_path(unsigned long ip, unsigned long sp)
{
	return gflux_local_return_source(ip, sp) || gflux_syscall_on_user_return_path(ip) ||
	       (ip >= (unsigned long)gflux_syscall_fast &&
		ip < (unsigned long)__gflux_syscall_fast_end) ||
	       (ip >= (unsigned long)gflux_syscall_rewrite_fast &&
		ip < (unsigned long)__gflux_syscall_rewrite_fast_end);
}

static irqreturn_t ipi_handler(int irq, void *dev_id)
{
	return IRQ_HANDLED;
}

static int gflux_ipi_set_affinity(struct irq_data *data,
				 const struct cpumask *dest, bool force)
{
	/*
	 * gFlux IPIs are delivered to their explicit target CPU independently of
	 * the generic IRQ affinity mask.  Accept userspace policy updates so the
	 * generic IRQ core can publish the requested mask through procfs.
	 */
	return IRQ_SET_MASK_OK;
}

static struct irq_chip gflux_ipi_irq_chip;

int gflux_ipi_init(void)
{
	int ret;

	ret = request_irq(GFLUX_IRQ_IPI, ipi_handler, IRQF_NO_THREAD, "gflux_ipi",
			  NULL);
	if (ret < 0) {
		pr_err("failed to register IPI irq %d\n", ret);
		return ret;
	}

	return 0;
}

void init_IRQ(void)
{
	gflux_ipi_irq_chip = dummy_irq_chip;
	gflux_ipi_irq_chip.name = "gflux-ipi";
	gflux_ipi_irq_chip.irq_set_affinity = gflux_ipi_set_affinity;
	irq_set_chip_and_handler(GFLUX_IRQ_IPI, &gflux_ipi_irq_chip,
				 handle_simple_irq);

	pr_info("irqs initialized\n");
}

void cpu_yield_to_irqs(void)
{
	cpu_relax();
}

/*
 * /proc/interrupts printing for arch specific interrupts
 */
int arch_show_interrupts(struct seq_file *p, int prec)
{
	return 0;
}

void gflux_uintr_send_ipi(int from, int to, int vector)
{
	/* r0 derives the sender from its GS state; `from` is no authority. */
	BUG_ON(vector < 0 || vector >= GFLUX_IPI_NR);
	BUG_ON(gflux_notify_send(to, GFLUX_UINTR_VEC_IPI_BASE + vector));
}

void gflux_uintr_send_uvec(int from, int to, int vector)
{
	BUG_ON(gflux_notify_send(to, vector));
}

#ifdef CONFIG_SMP
void arch_smp_send_reschedule(int cpu)
{
	gflux_uintr_send_ipi(raw_smp_processor_id(), cpu, GFLUX_IPI_RESCHED);
}

void arch_send_call_function_single_ipi(int cpu)
{
	gflux_uintr_send_ipi(raw_smp_processor_id(), cpu, GFLUX_IPI_CALLFUNC);
}

void gflux_tick_broadcast(int cpu)
{
	gflux_uintr_send_ipi(raw_smp_processor_id(), cpu, GFLUX_IPI_TICKBC);
}

void gflux_shutdown(int cpu)
{
	gflux_uintr_send_ipi(raw_smp_processor_id(), cpu, GFLUX_IPI_SHUTDOWN);
}

static void handle_ipi(struct pt_regs *regs)
{
	unsigned long uirrv = regs->uirrv;
	unsigned long vec = uirrv - GFLUX_UINTR_VECTOR_IPI;

	switch (vec) {
	case GFLUX_IPI_RESCHED:
		scheduler_ipi();
		break;
	case GFLUX_IPI_CALLFUNC:
		generic_smp_call_function_interrupt();
		break;
	case GFLUX_IPI_TICKBC:
		tick_receive_broadcast();
		break;
	case GFLUX_IPI_SHUTDOWN:
		gflux_cpu_exit();
		break;
	default:
		pr_err("Unknown IPI vector: %lu\n", vec);
		break;
	}
}
#endif /* CONFIG_SMP */

#ifdef CONFIG_SMP
void arch_send_call_function_ipi_mask(const struct cpumask *mask)
{
	int cpu;

	for_each_cpu(cpu, mask) {
		arch_send_call_function_single_ipi(cpu);
	}
}
#endif /* CONFIG_SMP */

static void do_irq(struct pt_regs *regs, int irq)
{
	struct pt_regs *old_regs;

	irq_enter_rcu();
	old_regs = set_irq_regs(regs);
	generic_handle_irq(irq);
#ifdef CONFIG_SMP
	if (irq == GFLUX_IRQ_IPI)
		handle_ipi(regs);
#endif
	set_irq_regs(old_regs);
	irq_exit_rcu();
}
static void gflux_uintr_dispatch_vector(struct pt_regs *regs, u64 vector)
{
	u64 saved_uirrv = regs->uirrv;

	regs->uirrv = vector;

	if (UINTR_IS(TIMER, vector)) {
		do_irq(regs, uintr_timer_irq);
	} else if (vector == GFLUX_CONSOLE_SOFT_VECTOR && gflux_console_irq >= 0) {
		do_irq(regs, gflux_console_irq);
	} else if (vector >= GFLUX_DEVICE_SOFT_VECTOR &&
		   vector < GFLUX_DEVICE_SOFT_VECTOR + GFLUX_DEVICE_IRQ_COUNT) {
		struct pt_regs *old_regs;

		irq_enter_rcu();
		old_regs = set_irq_regs(regs);
		gflux_handle_device_irq(vector - GFLUX_DEVICE_SOFT_VECTOR);
		set_irq_regs(old_regs);
		irq_exit_rcu();
	} else if (vector >= GFLUX_UINTR_VECTOR_IPI &&
		   vector < GFLUX_UINTR_VECTOR_IPI + GFLUX_IPI_NR) {
		do_irq(regs, GFLUX_IRQ_IPI);
	} else {
		pr_err("unknown UINTR vector: %llu\n",
		       (unsigned long long)vector);
	}
	regs->uirrv = saved_uirrv;
}
/*
 * Finish generic exit work, including a pending schedule, with task-owned
 * state. R0 has released its receiver claim; mark the captured frame for
 * software-IRQ exit work. The final architecture tail restores this task's
 * context locally; it does not acknowledge or consume an R0 return token.
 */
struct gflux_irq_user_exit {
	struct pt_regs *regs;
	struct pt_regs *old_regs;
};

asmlinkage __noreturn void gflux_uintr_user_exit(struct gflux_irq_user_exit *context)
{
	struct gflux_irq_user_exit saved = *context;
	struct pt_regs *regs = saved.regs;

	/* The task owns its registers before generic exit work can schedule. */
	regs->flags |= GFLUX_REGS_R0_ENTRY;
	regs->uirrv = 0;
	irqentry_exit_to_user_mode(regs);
	current->thread.regs = saved.old_regs;
	syscall_ret_to_user(regs);
	unreachable();
}

/*
 * User FPU and FSBASE state belongs to the task. Any sleepable signal or
 * reschedule work runs through gflux_uintr_user_exit after releasing the receiver.
 */
static __noreturn void uintr_handle_user(struct pt_regs *regs,
				       unsigned long interrupted_fsbase)
{
	struct pt_regs *old_regs = current->thread.regs;
	struct xregs_state *xstate = task_xstate(current);

#ifdef CONFIG_GFLUX_MPK
	if (unlikely(current->thread.xol))
		gflux_xol_interrupt(regs);
#endif
	current->thread.fsbase = interrupted_fsbase;
	current->thread.regs = regs;
	memset(&xstate->header, 0, sizeof(xstate->header));
	save_xstate_full(xstate);
	set_thread_flag(TIF_NEED_FPU_LOAD);
	gflux_tsc_enter_kernel_mode();

	irqentry_enter(regs);
	gflux_uintr_dispatch_vector(regs, regs->uirrv);

	if (read_thread_flags() & EXIT_TO_USER_MODE_WORK) {
		struct gflux_irq_user_exit context = {
			.regs = regs,
			.old_regs = old_regs,
		};

		__ret_from_uintr_user_exit(&context);
	}

	arch_exit_to_user_mode_prepare(regs, read_thread_flags());
	current->thread.regs = old_regs;
	exit_to_user_mode();
	__ret_from_uintr(regs
#ifdef CONFIG_GFLUX_MPK
			 , GFLUX_MPK_APP_PKRU
#endif
	);
}

/*
 * Kernel/runtime state belongs to this interruption frame. Keep one preempt
 * reference across IRQ exit so FSBASE, SIMD and a partial user-return
 * transition are restored before any kernel-boundary rescheduling. No R0
 * return slot remains live while this handler runs.
 */
static __noreturn void uintr_handle_kernel(struct pt_regs *regs,
					 struct xregs_state *interrupted_xstate,
					 unsigned long interrupted_fsbase,
					 bool restore_in_kernel
#ifdef CONFIG_GFLUX_MPK
					 , unsigned int interrupted_pkru
#endif
)
{
	struct pt_regs *old_regs = current->thread.regs;
	irqentry_state_t irq_state;
	bool restore_tsc;

	memset(&interrupted_xstate->header, 0,
	       sizeof(interrupted_xstate->header));
	save_xstate_full(interrupted_xstate);
	restore_tsc = gflux_tsc_enter_kernel_mode();

	current->thread.regs = regs;
	preempt_disable();
	irq_state = irqentry_enter(regs);
	gflux_uintr_dispatch_vector(regs, regs->uirrv);
	irqentry_exit(regs, irq_state);
	preempt_enable_no_resched();
	current->thread.regs = old_regs;

	if (restore_in_kernel)
		this_cpu_write(tls_pcpu.in_kernel, false);
	wrfsbase(interrupted_fsbase);
	gflux_tsc_restore_user_mode(restore_tsc);
	BUG_ON(restore_xstate(interrupted_xstate));
	__ret_from_uintr(regs
#ifdef CONFIG_GFLUX_MPK
			 , interrupted_pkru
#endif
	);
}

/*
 * Assembly captures GPRs, FSBASE and PKRU with software IRQs disabled. Classify the context
 * using only integer state; each path saves SIMD to its owner before calling
 * any IRQ code.
 */
asmlinkage __noreturn void uintr_handler(
	struct pt_regs *regs
#ifdef CONFIG_GFLUX_MPK
	, unsigned int interrupted_pkru
#endif
	, struct xregs_state *interrupted_xstate
)
{
	unsigned long interrupted_fsbase = regs->orig_ax;
#ifndef CONFIG_GFLUX_MPK
	bool on_task_stack =
		regs->sp >= (unsigned long)task_stack_page(current) &&
		regs->sp < task_stack_top(current);
#endif
	bool on_user_return_path = gflux_uintr_on_user_return_path(regs->ip, regs->sp);
	bool from_user, restore_in_kernel;

	/* Only the captured domain and audited transition PC identify source
	 * privilege. An App-selected RSP inside a kernel stack is not authority.
	 */
#ifdef CONFIG_GFLUX_MPK
	BUG_ON(interrupted_pkru != GFLUX_MPK_KERNEL_PKRU &&
	       interrupted_pkru != GFLUX_MPK_APP_PKRU);
	from_user = !on_user_return_path &&
		    interrupted_pkru == GFLUX_MPK_APP_PKRU;
#else
	from_user = !on_task_stack && !on_user_return_path &&
		    !this_cpu_read(tls_pcpu.in_kernel);
#endif
	restore_in_kernel = !from_user && !this_cpu_read(tls_pcpu.in_kernel);
	if (restore_in_kernel)
		this_cpu_write(tls_pcpu.in_kernel, true);
	regs->umode = from_user;
	regs->orig_ax = -1;

	if (from_user)
		uintr_handle_user(regs, interrupted_fsbase);
	uintr_handle_kernel(regs, interrupted_xstate, interrupted_fsbase,
			    restore_in_kernel
#ifdef CONFIG_GFLUX_MPK
			    , interrupted_pkru
#endif
	);
}

void kernel_fpu_begin(void)
{
	preempt_disable();

	if (!test_thread_flag(TIF_NEED_FPU_LOAD) &&
	    test_thread_flag(TIF_USER)) {
		save_xstate_full(task_xstate(current));
		set_thread_flag(TIF_NEED_FPU_LOAD);
	}
}

void kernel_fpu_end(void)
{
	preempt_enable();
}
