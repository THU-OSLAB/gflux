// SPDX-License-Identifier: GPL-2.0+
/*
 * Guest interrupts on host/linux: the timer, IPIs, queued host signals and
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
#include <linux/slab.h>
#include <asm/irq.h>
#include <asm/irq_regs.h>
#include <asm/event.h>
#include <asm/host_signal.h>
#include <asm/switcher.h>
#include <gflux/linux/guest_image.h>

extern int gflux_timer_irq;

static irqreturn_t ipi_handler(int irq, void *dev_id)
{
	return IRQ_HANDLED;
}

/* IPIs go to their explicit target; accept any affinity policy. */
static int gflux_ipi_set_affinity(struct irq_data *data,
				  const struct cpumask *dest, bool force)
{
	return IRQ_SET_MASK_OK;
}

static struct irq_chip gflux_ipi_irq_chip;

int gflux_ipi_init(void)
{
	int ret = request_irq(GFLUX_IRQ_IPI, ipi_handler, IRQF_NO_THREAD,
			      "gflux_ipi", NULL);

	if (ret < 0)
		pr_err("failed to register IPI irq %d\n", ret);
	return ret;
}

void init_IRQ(void)
{
	/* The IPI has a fixed Linux IRQ number; timer IRQs allocate on demand. */
	int ret = irq_alloc_desc_at(GFLUX_IRQ_IPI, NUMA_NO_NODE);

	if (ret < 0)
		panic("cannot allocate gflux IPI descriptor %d: %d", GFLUX_IRQ_IPI, ret);
	gflux_ipi_irq_chip = dummy_irq_chip;
	gflux_ipi_irq_chip.name = "gflux-ipi";
	gflux_ipi_irq_chip.irq_set_affinity = gflux_ipi_set_affinity;
	irq_set_chip_and_handler(GFLUX_IRQ_IPI, &gflux_ipi_irq_chip,
				 handle_simple_irq);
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

	/* A queued signal keeps its original PID even if that task exits. */
	target = get_pid_task(entry->sig_pid, PIDTYPE_PID);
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
	struct llist_node *node;
	struct gflux_sig_entry *entry, *next;

	while ((node = gflux_sig_take_batch(raw_smp_processor_id()))) {
		llist_for_each_entry_safe(entry, next, node, sig_node) {
			deliver_signal(entry);
			if (entry->sig_pid)
				put_pid(entry->sig_pid);
			kfree(entry);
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
