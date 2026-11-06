// SPDX-License-Identifier: GPL-2.0
#include <linux/context_tracking_irq.h>
#include <linux/percpu.h>
#include <linux/pid.h>
#include <linux/rcupdate.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <asm/signal.h>
#include <asm/uintr.h>
#include <uapi/asm/flux_oci.h>

#define HOST_SIGNAL_SLOTS 64

struct host_signal {
	kernel_siginfo_t info;
	struct pid *pid;
	bool ready;
};

struct host_signal_queue {
	unsigned long head;
	unsigned long tail;
	struct host_signal slots[HOST_SIGNAL_SLOTS];
};

struct host_signal_target {
	struct rcu_head rcu;
	struct pid *pid;
};

static DEFINE_PER_CPU(struct host_signal_queue, host_signals);
static struct host_signal_target __rcu *init_target;

static void release_target(struct rcu_head *rcu)
{
	struct host_signal_target *target =
		container_of(rcu, struct host_signal_target, rcu);

	put_pid(target->pid);
	kfree(target);
}

void flux_signal_register_init_task(struct task_struct *task)
{
	struct host_signal_target *target =
		kmalloc(sizeof(*target), GFP_KERNEL);
	struct host_signal_target *old;

	if (!target)
		panic("cannot register Flux signal target");
	target->pid = get_task_pid(task, PIDTYPE_PID);
	old = rcu_replace_pointer(init_target, target, true);
	if (old)
		call_rcu(&old->rcu, release_target);
}

void flux_signal_unregister_init_task(struct task_struct *task)
{
	struct host_signal_target *target;

	target = rcu_replace_pointer(init_target, NULL, true);
	if (target) {
		WARN_ON_ONCE(task && target->pid != task_pid(task));
		call_rcu(&target->rcu, release_target);
	}
}

static struct pid *signal_target(bool control)
{
	struct host_signal_target *target;
	struct pid *pid;

	if (!control && test_thread_flag(TIF_USER))
		return get_task_pid(current, PIDTYPE_PID);
	rcu_read_lock();
	target = rcu_dereference(init_target);
	pid = target ? get_pid(target->pid) : NULL;
	rcu_read_unlock();
	return pid;
}

int flux_riscv_queue_host_signal(int signal, const siginfo_t *info)
{
	struct host_signal_queue *queue = raw_cpu_ptr(&host_signals);
	struct host_signal *slot;
	unsigned long head;
	unsigned int packed;
	unsigned int requested;
	bool control = false;

	/* A native host signal can interrupt a LibOS allocator or signal lock. */
	do {
		head = READ_ONCE(queue->head);
		/* Pair with tail publication before reusing a consumed slot. */
		if (head - smp_load_acquire(&queue->tail) >= HOST_SIGNAL_SLOTS)
			return -ENOSPC;
	} while (cmpxchg(&queue->head, head, head + 1) != head);

	slot = &queue->slots[head % HOST_SIGNAL_SLOTS];
	memcpy(&slot->info, info, sizeof(slot->info));
	slot->info.si_signo = signal;
	if (signal == FLUX_SIGNAL_CTRL_DOORBELL && info->si_code == SI_QUEUE) {
		packed = (unsigned int)info->si_value.sival_int;
		requested = flux_signal_ctrl_signo(packed);
		if (flux_signal_ctrl_op(packed) == FLUX_SIGNAL_CTRL_KILL &&
		    requested && requested <= _NSIG) {
			slot->info.si_signo = requested;
			control = true;
		}
	}
	/* The interrupted CPU may be in an RCU quiescent state. */
	preempt_disable_notrace();
	ct_nmi_enter();
	slot->pid = signal_target(control);
	ct_nmi_exit();
	preempt_enable_no_resched_notrace();
	/* Publish the payload and PID only after both are initialized. */
	smp_store_release(&slot->ready, true);
	flux_uintr_defer_signal_delivery(raw_smp_processor_id());
	return 0;
}

void flux_riscv_deliver_host_signals(void)
{
	struct host_signal_queue *queue = this_cpu_ptr(&host_signals);
	struct task_struct *target;
	struct host_signal *slot;
	unsigned long tail;

	/* UIE stays clear: a nested host producer only publishes new slots. */
	lockdep_assert_irqs_disabled();
	for (;;) {
		tail = READ_ONCE(queue->tail);
		if (tail == READ_ONCE(queue->head))
			break;
		slot = &queue->slots[tail % HOST_SIGNAL_SLOTS];
		/* A nested producer can reserve a slot before its parent is ready. */
		if (!smp_load_acquire(&slot->ready))
			break;
		target = get_pid_task(slot->pid, PIDTYPE_PID);
		if (target) {
			send_sig_info(slot->info.si_signo, &slot->info, target);
			put_task_struct(target);
		}
		put_pid(slot->pid);
		WRITE_ONCE(slot->ready, false);
		/* All reads and reference drops precede reuse by a producer. */
		smp_store_release(&queue->tail, tail + 1);
	}
}
