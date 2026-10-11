// SPDX-License-Identifier: GPL-2.0+
#define pr_fmt(fmt) "irq: " fmt

#include <linux/types.h>
#include <linux/mm.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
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
#include <asm/fpu.h>
#include <asm/syscall.h>
#include <asm/xol.h>
#include <asm/signal.h>
#include <asm/notify.h>
#include <asm/exception.h>
#include <asm/return.h>
#include <asm/entry.h>
#include <asm/platform.h>

#include <uapi/gflux/ops.h>
#include <uapi/gflux/mpk.h>
#include <uapi/gflux/boot.h>

extern int gflux_timer_irq;

static __noreturn void irq_return(struct pt_regs *regs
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

/* Registered once per CPU; never shared with an application domain. */
DEFINE_PER_CPU_SHARED_ALIGNED(struct gflux_notify_state, gflux_irq_state);
EXPORT_PER_CPU_SYMBOL(gflux_irq_state);

#if defined(CONFIG_GFLUX_SELFTEST) && defined(CONFIG_SMP)
/* A call-function queue can also be drained by Linux's idle task. Arm a
 * callback for the real reschedule IRQ rather than treating that queue's
 * invocation context as hardware-interrupt evidence.
 */
static DEFINE_PER_CPU(void (*)(void *), gflux_test_irq_fn);
static DEFINE_PER_CPU(void *, gflux_test_irq_argument);

void gflux_test_resched_callback(void (*fn)(void *), void *argument)
{
	BUG_ON(!irqs_disabled() || this_cpu_read(gflux_test_irq_fn));
	this_cpu_write(gflux_test_irq_argument, argument);
	this_cpu_write(gflux_test_irq_fn, fn);
	BUG_ON(gflux_notify_send(raw_smp_processor_id(),
	          GFLUX_NOTIFY_IPI_BASE + GFLUX_IPI_RESCHED));
	local_irq_enable();
	local_irq_disable();
	BUG_ON(this_cpu_read(gflux_test_irq_fn));
}

static void gflux_run_test_irq_callback(void)
{
	void (*fn)(void *) = this_cpu_read(gflux_test_irq_fn);
	void *argument = this_cpu_read(gflux_test_irq_argument);

	if (fn) {
	    this_cpu_write(gflux_test_irq_fn, NULL);
	    fn(argument);
	}
}
#endif

#ifdef CONFIG_SMP
static void handle_ipi(struct pt_regs *regs);
#endif

static irqreturn_t ipi_handler(int irq, void *dev_id)
{
#ifdef CONFIG_SMP
	handle_ipi(get_irq_regs());
#endif
	return IRQ_HANDLED;
}

static struct irq_chip gflux_ipi_irq_chip;
static struct irq_desc *gflux_ipi_desc;

int gflux_ipi_init(void)
{
	int ret;

	ret = request_irq(GFLUX_IRQ_IPI, ipi_handler,
			  IRQF_PERCPU | IRQF_NO_THREAD | IRQF_NO_SUSPEND | IRQF_NO_DEBUG,
			  "gflux_ipi",
			  NULL);
	if (ret < 0) {
		pr_err("failed to register IPI irq %d\n", ret);
		return ret;
	}

	return 0;
}

void init_IRQ(void)
{
#ifdef CONFIG_SPARSE_IRQ
	/* Reserve only the fixed IPI number. Other descriptors are created by
	 * timer/device admission; NR_IRQS remains the numbering capacity.
	 */
	if (irq_alloc_desc_at(GFLUX_IRQ_IPI, NUMA_NO_NODE) < 0)
		panic("cannot allocate gFlux IPI descriptor");
#endif
	gflux_ipi_desc = irq_to_desc(GFLUX_IRQ_IPI);
	BUG_ON(!gflux_ipi_desc);
	gflux_ipi_irq_chip = dummy_irq_chip;
	gflux_ipi_irq_chip.name = "gflux-ipi";
	/* IPIs target explicit CPUs. A shared simple-IRQ descriptor needlessly
	 * serializes receivers and bounces its lock/status cacheline. Keep the
	 * generic per-CPU accounting/action/trace path without that shared lock.
	 * IRQF_NO_DEBUG excludes the shared-line spurious IRQ detector, whose
	 * global counters are also inappropriate for concurrent per-CPU IPIs.
	 */
	irq_set_chip_and_handler(GFLUX_IRQ_IPI, &gflux_ipi_irq_chip,
				 handle_percpu_irq);

	pr_info("irqs initialized\n");
}

/*
 * /proc/interrupts printing for arch specific interrupts
 */
int arch_show_interrupts(struct seq_file *p, int prec)
{
	return 0;
}

#ifdef CONFIG_SMP
static void send_ipi(int to, int vector)
{
	BUG_ON(vector < 0 || vector >= GFLUX_IPI_NR);
	BUG_ON(gflux_notify_send(to, GFLUX_NOTIFY_IPI_BASE + vector));
}

void arch_smp_send_reschedule(int cpu)
{
	send_ipi(cpu, GFLUX_IPI_RESCHED);
}

void arch_send_call_function_single_ipi(int cpu)
{
	send_ipi(cpu, GFLUX_IPI_CALLFUNC);
}

void gflux_tick_broadcast(int cpu)
{
	send_ipi(cpu, GFLUX_IPI_TICKBC);
}

void gflux_shutdown(int cpu)
{
	send_ipi(cpu, GFLUX_IPI_SHUTDOWN);
}

static void handle_ipi(struct pt_regs *regs)
{
	unsigned long uirrv = regs->uirrv;
	unsigned long vec = uirrv - GFLUX_NOTIFY_IPI_BASE;

	switch (vec) {
	case GFLUX_IPI_RESCHED:
#ifdef CONFIG_GFLUX_SELFTEST
		gflux_run_test_irq_callback();
#endif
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

static void do_irq(struct pt_regs *regs, struct irq_desc *desc)
{
	struct pt_regs *old_regs;

	irq_enter_rcu();
	old_regs = set_irq_regs(regs);
	handle_irq_desc(desc);
	set_irq_regs(old_regs);
	irq_exit_rcu();
}
static void gflux_irq_dispatch_vector(struct pt_regs *regs, u64 vector)
{
	u64 saved_uirrv = regs->uirrv;

	regs->uirrv = vector;

	if (vector == GFLUX_NOTIFY_TIMER) {
		do_irq(regs, gflux_timer_desc);
	} else if (vector == GFLUX_NOTIFY_CONSOLE && gflux_console_irq >= 0) {
		do_irq(regs, irq_to_desc(gflux_console_irq));
	} else if (vector >= GFLUX_NOTIFY_DEVICE_BASE &&
		   vector < GFLUX_NOTIFY_DEVICE_BASE + GFLUX_NOTIFY_DEVICE_COUNT) {
		struct pt_regs *old_regs;

		irq_enter_rcu();
		old_regs = set_irq_regs(regs);
		gflux_handle_device_irq(vector - GFLUX_NOTIFY_DEVICE_BASE);
		set_irq_regs(old_regs);
		irq_exit_rcu();
	} else if (vector >= GFLUX_NOTIFY_IPI_BASE &&
		   vector < GFLUX_NOTIFY_IPI_BASE + GFLUX_IPI_NR) {
		do_irq(regs, gflux_ipi_desc);
	} else {
		pr_err("unknown notification vector: %llu\n",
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
static __noreturn void irq_exit_to_user(struct pt_regs *regs,
				       struct pt_regs *old_regs)
{
	/* The task owns its registers before generic exit work can schedule. */
	regs->flags |= GFLUX_REGS_R0_ENTRY;
	regs->uirrv = 0;
	irqentry_exit_to_user_mode(regs);
	current->thread.regs = old_regs;
	syscall_ret_to_user(regs);
	unreachable();
}

/*
 * User FPU and FSBASE state belongs to the task. Any sleepable signal or
 * reschedule work runs through irq_exit_to_user after releasing the receiver.
 */
static __noreturn void irq_handle_user(struct pt_regs *regs,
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

	irqentry_enter(regs);
	gflux_irq_dispatch_vector(regs, regs->uirrv);

	if (read_thread_flags() & EXIT_TO_USER_MODE_WORK)
		irq_exit_to_user(regs, old_regs);

	arch_exit_to_user_mode_prepare(regs, read_thread_flags());
	current->thread.regs = old_regs;
	exit_to_user_mode();
	irq_return(regs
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
static __noreturn void irq_handle_kernel(struct pt_regs *regs,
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

	memset(&interrupted_xstate->header, 0,
	       sizeof(interrupted_xstate->header));
	save_xstate_full(interrupted_xstate);

	current->thread.regs = regs;
	preempt_disable();
	irq_state = irqentry_enter(regs);
	gflux_irq_dispatch_vector(regs, regs->uirrv);
	irqentry_exit(regs, irq_state);
	preempt_enable_no_resched();
	current->thread.regs = old_regs;

	if (restore_in_kernel)
		this_cpu_write(tls_pcpu.in_kernel, false);
	wrfsbase(interrupted_fsbase);
	BUG_ON(restore_xstate(interrupted_xstate));
	irq_return(regs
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
asmlinkage __noreturn void gflux_irq_handler(
	struct pt_regs *regs
#ifdef CONFIG_GFLUX_MPK
	, unsigned int interrupted_pkru
#endif
	, struct xregs_state *interrupted_xstate
)
{
	unsigned long interrupted_fsbase = regs->orig_ax;
	bool from_user, restore_in_kernel;

	/* Only the captured domain and audited transition PC identify source
	 * privilege. An App-selected RSP inside a kernel stack is not authority.
	 */
	this_cpu_inc(gflux_async_sequence);
#ifndef CONFIG_GFLUX_MPK
	unsigned int interrupted_pkru = GFLUX_MPK_KERNEL_PKRU;
#endif
	from_user = gflux_entry_from_user(regs, interrupted_pkru,
		this_cpu_read(tls_pcpu.in_kernel));
	restore_in_kernel = !from_user && !this_cpu_read(tls_pcpu.in_kernel);
	if (restore_in_kernel)
		this_cpu_write(tls_pcpu.in_kernel, true);
	regs->umode = from_user;
	regs->orig_ax = -1;

	if (from_user)
		irq_handle_user(regs, interrupted_fsbase);
	irq_handle_kernel(regs, interrupted_xstate, interrupted_fsbase,
			    restore_in_kernel
#ifdef CONFIG_GFLUX_MPK
			    , interrupted_pkru
#endif
	);
}
