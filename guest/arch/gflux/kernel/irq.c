// SPDX-License-Identifier: GPL-2.0+
/*
 * Guest interrupts on host: the timer, IPIs, queued host signals and
 * dynamically bound host descriptor events, all delivered as guest vectors
 * through the thread state page.
 */
#define pr_fmt(fmt) "irq: " fmt

#include <linux/types.h>
#include <linux/mm.h>
#include <linux/irq.h>
#include <linux/irqchip.h>
#include <linux/hardirq.h>
#include <linux/interrupt.h>
#include <linux/tick.h>
#include <linux/sched/signal.h>
#include <linux/sched/task_stack.h>
#include <linux/pid_namespace.h>
#include <linux/rcupdate.h>
#include <asm/irq.h>
#include <asm/irq_regs.h>
#include <asm/event.h>
#include <asm/host_signal.h>
#include <asm/switcher.h>
#include <gflux/guest_image.h>

extern int gflux_timer_irq;

void init_IRQ(void)
{
	/* Timer IRQs allocate dynamically; IPIs and host events dispatch by vector. */
}

#ifdef CONFIG_SMP
void arch_smp_send_reschedule(int cpu)
{
	gflux_send_ipi(cpu, GFLUX_IPI_RESCHED);
}

void arch_send_call_function_single_ipi(int cpu)
{
	gflux_send_ipi(cpu, GFLUX_IPI_CALLFUNC);
}

void arch_send_call_function_ipi_mask(const struct cpumask *mask)
{
	int cpu;

	for_each_cpu(cpu, mask)
		gflux_send_ipi(cpu, GFLUX_IPI_CALLFUNC);
}

void gflux_tick_broadcast(int cpu)
{
	gflux_send_ipi(cpu, GFLUX_IPI_TICKBC);
}

void gflux_shutdown(int cpu)
{
	gflux_send_ipi(cpu, GFLUX_IPI_SHUTDOWN);
}

static void handle_ipi(unsigned int ipi)
{
	switch (ipi) {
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
	}
}
#endif

static void deliver_signal(struct gflux_sig_entry *entry)
{
	struct task_struct *target;
	kernel_siginfo_t info;
	int ret;

	if (entry->sig_target_pid <= 0)
		return;

	rcu_read_lock();
	target = find_task_by_pid_ns(entry->sig_target_pid, &init_pid_ns);
	if (target)
		get_task_struct(target);
	rcu_read_unlock();
	if (!target)
		return;
	switch (entry->sig_nr) {
	case SIGSEGV:
	case SIGBUS:
	case SIGILL:
	case SIGFPE:
	case SIGTRAP:
		ret = send_sig_fault(entry->sig_nr, entry->sig_code,
				     (void __user *)entry->sig_addr, target);
		break;
	default:
		if (entry->sig_has_info) {
			clear_siginfo(&info);
			info.si_signo = entry->sig_nr;
			info.si_errno = entry->sig_info_errno;
			info.si_code = entry->sig_code;
			info.si_pid = entry->sig_info_pid;
			info.si_uid = entry->sig_info_uid;
			ret = send_sig_info(entry->sig_nr, &info, target);
		} else {
			ret = send_sig(entry->sig_nr, target, 1);
		}
		break;
	}
	if (ret)
		pr_warn("failed to inject signal %d (ret=%d)\n", entry->sig_nr, ret);
	put_task_struct(target);
}

/* Deliver the host signals queued for this CPU to their guest tasks. */
static void handle_signals(void)
{
	int cpu = raw_smp_processor_id();
	struct llist_node *node;
	struct gflux_sig_entry *entry, *next;

	while ((node = gflux_sig_take_batch(cpu))) {
		llist_for_each_entry_safe(entry, next, node, sig_node) {
			deliver_signal(entry);
			gflux_sig_free(cpu, entry);
		}
	}
}

/* Run guest vector as a hardware interrupt of the context in regs. */
void gflux_dispatch_vector(struct pt_regs *regs, unsigned int vector)
{
	struct pt_regs *old_regs;

	irq_enter_rcu();
	old_regs = set_irq_regs(regs);
	if (vector == GFLUX_IRQ_VECTOR_TIMER)
		generic_handle_irq(gflux_timer_irq);
	else if (vector == GFLUX_IRQ_VECTOR_SIGNAL)
		handle_signals();
	else if (vector >= GFLUX_HOST_EVENT_VECTOR_BASE &&
		 vector < GFLUX_HOST_EVENT_VECTOR_BASE +
				  GFLUX_HOST_EVENT_VECTOR_COUNT)
		gflux_host_event_dispatch(vector);
#ifdef CONFIG_SMP
	else
		handle_ipi(vector - GFLUX_IRQ_VECTOR_IPI);
#endif
	set_irq_regs(old_regs);
	irq_exit_rcu();
}
